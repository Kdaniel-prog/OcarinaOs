/*
 * hal/net/lan.c — OcarinaOs Wired Ethernet HAL
 *
 * Probes PCI for:
 *   Intel e1000 family  (vendor 0x8086, 82540/82545/82574/…)
 *   Realtek RTL8139     (vendor 0x10EC, device 0x8139)
 *
 * Reads MAC, link state and speed directly from hardware registers.
 * DHCP / static IP configuration is still a stub (real TCP/IP stack TBD).
 */

#include "lan.h"
#include "platform/serial.h"
#include <stdint.h>
#include <stddef.h>

/* ── I/O port helpers ─────────────────────────────────────────────────────── */
static inline void   _outl(uint16_t p, uint32_t v){ __asm__ volatile("outl %0,%1"::"a"(v),"Nd"(p)); }
static inline void   _outb(uint16_t p, uint8_t  v){ __asm__ volatile("outb %0,%1"::"a"(v),"Nd"(p)); }
static inline uint32_t _inl(uint16_t p){ uint32_t v; __asm__ volatile("inl %1,%0":"=a"(v):"Nd"(p)); return v; }
static inline uint8_t  _inb(uint16_t p){ uint8_t  v; __asm__ volatile("inb %1,%0":"=a"(v):"Nd"(p)); return v; }

/* ── PCI config space ─────────────────────────────────────────────────────── */
#define PCI_CFG_ADDR 0xCF8
#define PCI_CFG_DATA 0xCFC

static uint32_t pci_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off){
    _outl(PCI_CFG_ADDR, 0x80000000u|((uint32_t)bus<<16)|((uint32_t)dev<<11)|((uint32_t)fn<<8)|(off&0xFCu));
    return _inl(PCI_CFG_DATA);
}
static void pci_write32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint32_t v){
    _outl(PCI_CFG_ADDR, 0x80000000u|((uint32_t)bus<<16)|((uint32_t)dev<<11)|((uint32_t)fn<<8)|(off&0xFCu));
    _outl(PCI_CFG_DATA, v);
}

/* ── MMIO mapper (same as virtio_gpu.c) ───────────────────────────────────── */
extern uint64_t vmm_map_mmio(uint64_t phys, uint64_t size);

/* ── String helpers ───────────────────────────────────────────────────────── */
static void ln_scopy(char *d, const char *s, int max){
    int i=0; while(i<max-1&&s[i]){d[i]=s[i];i++;} d[i]=0;
}
static void fmt_mac(char *buf, const uint8_t m[6]){
    const char *h="0123456789ABCDEF";
    int p=0;
    for(int i=0;i<6;i++){
        buf[p++]=h[m[i]>>4]; buf[p++]=h[m[i]&0xF];
        if(i<5) buf[p++]=':';
    }
    buf[p]=0;
}
static void ln_itoa(int v, char *buf){
    if(v==0){buf[0]='0';buf[1]=0;return;}
    char tmp[12]; int i=0;
    while(v>0){tmp[i++]=(char)('0'+(v%10));v/=10;}
    int j=0; while(i>0) buf[j++]=tmp[--i]; buf[j]=0;
}

/* ══════════════════════════════════════════════════════════════════════════════
 * Intel e1000 family
 * ══════════════════════════════════════════════════════════════════════════════ */
#define E1000_STATUS   0x0008u
#define E1000_RAL0     0x5400u
#define E1000_RAH0     0x5404u

/* TX/RX ring registers */
#define E1000_IMC    0x00D8u
#define E1000_RCTL   0x0100u
#define E1000_TCTL   0x0400u
#define E1000_TIPG   0x0410u
#define E1000_RDBAL  0x2800u
#define E1000_RDBAH  0x2804u
#define E1000_RDLEN  0x2808u
#define E1000_RDH    0x2810u
#define E1000_RDT    0x2818u
#define E1000_TDBAL  0x3800u
#define E1000_TDBAH  0x3804u
#define E1000_TDLEN  0x3808u
#define E1000_TDH    0x3810u
#define E1000_TDT    0x3818u

#define RCTL_EN    (1u<<1)
#define RCTL_BAM   (1u<<15)
#define RCTL_SECRC (1u<<26)
#define TCTL_EN    (1u<<1)
#define TCTL_PSP   (1u<<3)

/* Legacy RX/TX descriptors */
typedef struct __attribute__((packed)) {
    uint64_t addr;
    uint16_t len, checksum;
    uint8_t  status, errors;
    uint16_t special;
} e1000_rx_desc_t;

typedef struct __attribute__((packed)) {
    uint64_t addr;
    uint16_t len;
    uint8_t  cso, cmd, status, css;
    uint16_t special;
} e1000_tx_desc_t;

#define RX_NUM  32
#define TX_NUM  32
#define PKT_SZ  2048

static e1000_rx_desc_t *g_rxd = NULL;
static e1000_tx_desc_t *g_txd = NULL;
static uint8_t         *g_rxb = NULL;
static uint8_t         *g_txb = NULL;
static uint32_t         g_rx_head = 0;
static uint32_t         g_tx_tail = 0;

#define E1000_STATUS_FD    (1u<<0)
#define E1000_STATUS_LU    (1u<<1)
#define E1000_STATUS_SPEED (3u<<6)
#define E1000_SP_10        (0u<<6)
#define E1000_SP_100       (1u<<6)
#define E1000_SP_1G        (2u<<6)

/* Known e1000 PCI device IDs (vendor always 0x8086) */
static const uint16_t g_e1000_ids[] = {
    0x100E, /* 82540EM      — QEMU default e1000  */
    0x100F, /* 82545EM copper                      */
    0x1010, /* 82546EB copper                      */
    0x1011, /* 82543GC fiber                       */
    0x1013, /* 82541EI                              */
    0x1018, /* 82541EI mobile                       */
    0x1019, /* 82547EI                              */
    0x101A, /* 82547EI mobile                       */
    0x1026, /* 82545GM copper                       */
    0x105E, /* 82571EB copper                       */
    0x10D3, /* 82574L  (e1000e)                     */
    0x10EA, /* 82577LM                              */
    0x0000
};

/* ══════════════════════════════════════════════════════════════════════════════
 * Realtek RTL8139
 * ══════════════════════════════════════════════════════════════════════════════ */
#define RTL_MSR        0x58u   /* MediaStatus register */
#define RTL_MSR_LNKFAIL (1u<<2)
#define RTL_MSR_SPEED10 (1u<<3)

/* ── Internal state ─────────────────────────────────────────────────────── */
typedef enum { NIC_NONE=0, NIC_E1000, NIC_RTL8139 } nic_type_t;

static nic_type_t   g_nic     = NIC_NONE;
static uint64_t     g_mmio    = 0;     /* virtual base of MMIO BAR (e1000) */
static uint16_t     g_iobase  = 0;     /* I/O BAR base (rtl8139)           */
static uint8_t      g_mac[6]  = {0};
static int          g_link_up = 0;
static int          g_speed   = 0;
static int          g_duplex  = 0;

static lan_state_t   g_lan_state = LAN_DISCONNECTED;
static char          g_lan_ip[16]= "";
static lan_ip_mode_t g_lan_mode  = LAN_IP_DHCP;

/* ── e1000 MMIO helpers ───────────────────────────────────────────────────── */
static inline uint32_t e1000_rd(uint32_t off){
    volatile uint32_t *p = (volatile uint32_t *)(g_mmio + off);
    return *p;
}
static inline void e1000_wr(uint32_t off, uint32_t v){
    volatile uint32_t *p = (volatile uint32_t *)(g_mmio + off);
    *p = v;
}

/* ── Live link read (shared) ──────────────────────────────────────────────── */
static void read_link(void){
    if(g_nic==NIC_E1000 && g_mmio){
        uint32_t st = e1000_rd(E1000_STATUS);
        g_link_up = (st & E1000_STATUS_LU) ? 1 : 0;
        g_duplex  = (st & E1000_STATUS_FD) ? 1 : 0;
        uint32_t sp = st & E1000_STATUS_SPEED;
        g_speed = (sp==E1000_SP_10) ? 10 : (sp==E1000_SP_100) ? 100 : 1000;
    } else if(g_nic==NIC_RTL8139 && g_iobase){
        uint8_t msr = _inb((uint16_t)(g_iobase + RTL_MSR));
        g_link_up = (msr & RTL_MSR_LNKFAIL) ? 0 : 1;
        g_speed   = (msr & RTL_MSR_SPEED10)  ? 10 : 100;
        g_duplex  = 1;
    }
}

/* ── PCI probe: e1000 ─────────────────────────────────────────────────────── */
static int probe_e1000(void){
    for(uint32_t bus=0; bus<8; bus++){
        for(uint32_t dev=0; dev<32; dev++){
            uint32_t id = pci_read32((uint8_t)bus,(uint8_t)dev,0,0);
            if((id & 0xFFFF) != 0x8086) continue;
            uint16_t did = (uint16_t)(id >> 16);
            int match = 0;
            for(int i=0; g_e1000_ids[i]; i++) if(g_e1000_ids[i]==did){ match=1; break; }
            if(!match) continue;

            serial_puts("[LAN] e1000 bus=");
            { char b[4]; ln_itoa((int)bus,b); serial_puts(b); }
            serial_puts(" dev=");
            { char b[4]; ln_itoa((int)dev,b); serial_puts(b); }
            serial_puts(" did=0x");
            { const char *h="0123456789ABCDEF";
              char b[5]; b[0]=h[(did>>12)&0xF]; b[1]=h[(did>>8)&0xF];
                         b[2]=h[(did>>4)&0xF];  b[3]=h[did&0xF]; b[4]=0;
              serial_puts(b); }
            serial_puts("\n");

            /* Enable bus-master + MMIO */
            uint32_t cmd = pci_read32((uint8_t)bus,(uint8_t)dev,0,4);
            pci_write32((uint8_t)bus,(uint8_t)dev,0,4, cmd|0x6u);

            /* BAR0 — may be 32-bit or 64-bit MMIO */
            uint32_t bar0 = pci_read32((uint8_t)bus,(uint8_t)dev,0,0x10);
            uint64_t phys;
            if((bar0 & 0x6u) == 0x4u){   /* 64-bit */
                uint32_t bar1 = pci_read32((uint8_t)bus,(uint8_t)dev,0,0x14);
                phys = ((uint64_t)bar1 << 32) | (bar0 & ~0xFu);
            } else {
                phys = bar0 & ~0xFu;
            }

            g_mmio = vmm_map_mmio(phys, 0x20000); /* 128 KB */
            if(!g_mmio){ serial_puts("[LAN] mmio map failed\n"); return -1; }

            /* MAC from Receive Address Low/High */
            uint32_t ral = e1000_rd(E1000_RAL0);
            uint32_t rah = e1000_rd(E1000_RAH0);
            g_mac[0]=(uint8_t)ral;      g_mac[1]=(uint8_t)(ral>>8);
            g_mac[2]=(uint8_t)(ral>>16); g_mac[3]=(uint8_t)(ral>>24);
            g_mac[4]=(uint8_t)rah;      g_mac[5]=(uint8_t)(rah>>8);

            g_nic = NIC_E1000;
            read_link();
            return 0;
        }
    }
    return -1;
}

/* ── PCI probe: RTL8139 ───────────────────────────────────────────────────── */
static int probe_rtl8139(void){
    for(uint32_t bus=0; bus<8; bus++){
        for(uint32_t dev=0; dev<32; dev++){
            uint32_t id = pci_read32((uint8_t)bus,(uint8_t)dev,0,0);
            if(id != 0x813910ECu) continue;
            serial_puts("[LAN] rtl8139 found\n");

            uint32_t cmd = pci_read32((uint8_t)bus,(uint8_t)dev,0,4);
            pci_write32((uint8_t)bus,(uint8_t)dev,0,4, cmd|0x5u);

            /* BAR0 is I/O */
            uint32_t bar0 = pci_read32((uint8_t)bus,(uint8_t)dev,0,0x10);
            g_iobase = (uint16_t)(bar0 & ~0x3u);

            /* MAC is at I/O base + 0..5 */
            for(int i=0;i<6;i++) g_mac[i] = _inb((uint16_t)(g_iobase+i));

            g_nic = NIC_RTL8139;
            read_link();
            return 0;
        }
    }
    return -1;
}

/* ════════════════════════════════════════════════════════════════════════════
 * e1000 packet ring — init, send, recv
 * ════════════════════════════════════════════════════════════════════════════ */
extern void    *phys_to_virt(uint64_t phys);
extern uint64_t virt_to_phys(void *virt);
extern void    *pmm_alloc_contiguous(uint64_t n);

int lan_ring_init(void){
    if(g_nic != NIC_E1000 || !g_mmio) return -1;

    /* Allocate 33 contiguous physical pages:
     *   page  0    : RX + TX descriptor rings (512 + 512 bytes)
     *   pages 1-16 : RX packet buffers  (32 × 2048 = 65536 bytes)
     *   pages 17-32: TX packet buffers  (32 × 2048 = 65536 bytes)  */
    void *base_phys = pmm_alloc_contiguous(33);
    if(!base_phys){ serial_puts("[LAN] ring alloc failed\n"); return -1; }

    uint64_t bp = (uint64_t)base_phys;
    g_rxd = (e1000_rx_desc_t *)phys_to_virt(bp);
    g_txd = (e1000_tx_desc_t *)phys_to_virt(bp + 512);
    g_rxb = (uint8_t *)phys_to_virt(bp + 4096);          /* page 1 */
    g_txb = (uint8_t *)phys_to_virt(bp + 4096 + 65536);  /* page 17 */

    uint64_t rxd_phys = bp;
    uint64_t txd_phys = bp + 512;
    uint64_t rxb_phys = bp + 4096;
    uint64_t txb_phys = bp + 4096 + 65536;

    /* Zero descriptor memory */
    for(int i=0;i<(int)(sizeof(e1000_rx_desc_t)*RX_NUM);i++) ((uint8_t*)g_rxd)[i]=0;
    for(int i=0;i<(int)(sizeof(e1000_tx_desc_t)*TX_NUM);i++) ((uint8_t*)g_txd)[i]=0;

    /* Fill RX descriptors with buffer addresses */
    for(int i=0;i<RX_NUM;i++){
        g_rxd[i].addr   = rxb_phys + (uint64_t)i*PKT_SZ;
        g_rxd[i].status = 0;
    }

    /* Disable all interrupts */
    e1000_wr(E1000_IMC, 0xFFFFFFFFu);

    /* RX ring */
    e1000_wr(E1000_RDBAL, (uint32_t)(rxd_phys & 0xFFFFFFFFu));
    e1000_wr(E1000_RDBAH, (uint32_t)(rxd_phys >> 32));
    e1000_wr(E1000_RDLEN, (uint32_t)(RX_NUM * sizeof(e1000_rx_desc_t)));
    e1000_wr(E1000_RDH, 0);
    e1000_wr(E1000_RDT, RX_NUM - 1);

    /* TX ring */
    e1000_wr(E1000_TDBAL, (uint32_t)(txd_phys & 0xFFFFFFFFu));
    e1000_wr(E1000_TDBAH, (uint32_t)(txd_phys >> 32));
    e1000_wr(E1000_TDLEN, (uint32_t)(TX_NUM * sizeof(e1000_tx_desc_t)));
    e1000_wr(E1000_TDH, 0);
    e1000_wr(E1000_TDT, 0);

    /* Set TX buffer phys base for send */
    (void)txb_phys; /* stored via g_txb virt below */
    /* Pre-fill TX descriptors with buffer addresses */
    for(int i=0;i<TX_NUM;i++)
        g_txd[i].addr = txb_phys + (uint64_t)i*PKT_SZ;

    /* Enable receive: unicast+broadcast, 2048-byte buffers, strip CRC */
    e1000_wr(E1000_RCTL, RCTL_EN | RCTL_BAM | RCTL_SECRC);
    /* Enable transmit: pad short packets */
    e1000_wr(E1000_TCTL, TCTL_EN | TCTL_PSP | (0x10u<<4) | (0x40u<<12));
    e1000_wr(E1000_TIPG, 0x00602008u);

    g_rx_head = 0;
    g_tx_tail = 0;
    serial_puts("[LAN] e1000 rings ready (32 RX, 32 TX)\n");
    return 0;
}

int lan_send_raw(const void *frame, uint16_t len){
    if(!g_txd || len > PKT_SZ) return -1;
    uint32_t slot = g_tx_tail % TX_NUM;
    /* Wait for descriptor to be free (DD set or first use) */
    int spins = 0;
    while(!(g_txd[slot].status & 0x01u) && g_txd[slot].len != 0){
        if(++spins > 100000) return -1; /* timeout */
    }
    /* Copy frame into TX buffer */
    uint8_t *dst = g_txb + (uint64_t)slot*PKT_SZ;
    const uint8_t *src = (const uint8_t *)frame;
    for(int i=0;i<len;i++) dst[i]=src[i];
    /* Set up descriptor */
    g_txd[slot].len    = len;
    g_txd[slot].cmd    = 0x0Bu; /* EOP | IFCS | RS */
    g_txd[slot].status = 0;
    g_txd[slot].cso    = 0;
    g_txd[slot].css    = 0;
    /* Ring the doorbell */
    g_tx_tail = (g_tx_tail + 1) % TX_NUM;
    e1000_wr(E1000_TDT, g_tx_tail);
    return 0;
}

int lan_recv_raw(void *buf, uint16_t max_len){
    if(!g_rxd) return 0;
    e1000_rx_desc_t *d = &g_rxd[g_rx_head];
    if(!(d->status & 0x01u)) return 0; /* not done yet */
    uint16_t len = d->len;
    if(len > max_len) len = max_len;
    uint8_t *src = g_rxb + (uint64_t)g_rx_head * PKT_SZ;
    uint8_t *dst = (uint8_t *)buf;
    for(int i=0;i<len;i++) dst[i]=src[i];
    /* Give descriptor back to hardware */
    d->status = 0;
    uint32_t old_tail = (g_rx_head + RX_NUM - 1) % RX_NUM;
    (void)old_tail;
    e1000_wr(E1000_RDT, g_rx_head);
    g_rx_head = (g_rx_head + 1) % RX_NUM;
    return (int)len;
}

void lan_get_mac(uint8_t mac[6]){
    for(int i=0;i<6;i++) mac[i]=g_mac[i];
}

/* ════════════════════════════════════════════════════════════════════════════
 * Public API
 * ════════════════════════════════════════════════════════════════════════════ */

int lan_init(void){
    serial_puts("[LAN] probing PCI for NIC\n");
    if(probe_e1000()   == 0) goto found;
    if(probe_rtl8139() == 0) goto found;
    serial_puts("[LAN] no NIC found\n");
    g_lan_state = LAN_DISCONNECTED;
    return -1;
found:
    g_lan_state = g_link_up ? LAN_LINK_UP : LAN_DISCONNECTED;
    return 0;
}

int lan_get_adapter(lan_adapter_t *out){
    if(!out || g_nic==NIC_NONE) return -1;
    read_link();   /* refresh from hardware */
    ln_scopy(out->iface, "eth0", 16);
    fmt_mac(out->mac, g_mac);
    out->link_up     = g_link_up;
    out->speed_mbps  = g_link_up ? g_speed : 0;
    out->duplex_full = g_duplex;
    return 0;
}

int lan_configure(lan_ip_mode_t mode, const lan_static_cfg_t *static_cfg){
    g_lan_mode  = mode;
    g_lan_state = LAN_CONFIGURING;
    if(mode == LAN_IP_DHCP){
        serial_puts("[LAN] DHCP (stub -> 192.168.1.100)\n");
        ln_scopy(g_lan_ip, "192.168.1.100", 16);
        g_lan_state = LAN_CONNECTED;
    } else if(mode == LAN_IP_STATIC){
        if(!static_cfg){ g_lan_state=LAN_ERROR; return -1; }
        serial_puts("[LAN] static IP "); serial_puts(static_cfg->ip); serial_puts("\n");
        ln_scopy(g_lan_ip, static_cfg->ip, 16);
        g_lan_state = LAN_CONNECTED;
    } else {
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

lan_state_t lan_status(void){ return g_lan_state; }
