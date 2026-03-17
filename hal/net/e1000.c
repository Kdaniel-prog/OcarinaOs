/*
 * hal/net/e1000.c — Intel 82540EM NIC driver
 * Tested with QEMU -net nic,model=e1000 -net user
 *
 * Uses legacy TX/RX descriptors with 32-slot rings.
 * Polling mode only (no IRQ handler needed for basic operation).
 */
#include "e1000.h"
#include "../../kernel/mm/vmm.h"   /* phys_to_virt */
#include "../../kernel/mm/pmm.h"   /* pmm_alloc    */
#include "../../kernel/mm/heap.h"
#include "../platform/serial.h"
#include <stdint.h>
#include <stddef.h>

/* ── PCI helpers (I/O port config space) ────────────────────────────────── */
static inline void outl_p(uint16_t p, uint32_t v){__asm__ volatile("outl %0,%1"::"a"(v),"Nd"(p));}
static inline uint32_t inl_p(uint16_t p){uint32_t v;__asm__ volatile("inl %1,%0":"=a"(v):"Nd"(p));return v;}

#define PCI_ADDR 0xCF8
#define PCI_DATA 0xCFC

static uint32_t pci_read(uint8_t bus,uint8_t dev,uint8_t fn,uint8_t reg){
    outl_p(PCI_ADDR, 0x80000000u|((uint32_t)bus<<16)|((uint32_t)dev<<11)|((uint32_t)fn<<8)|(reg&0xFC));
    return inl_p(PCI_DATA);
}
static void pci_write(uint8_t bus,uint8_t dev,uint8_t fn,uint8_t reg,uint32_t val){
    outl_p(PCI_ADDR, 0x80000000u|((uint32_t)bus<<16)|((uint32_t)dev<<11)|((uint32_t)fn<<8)|(reg&0xFC));
    outl_p(PCI_DATA, val);
}

/* ── e1000 MMIO registers ────────────────────────────────────────────────── */
#define E1000_CTRL   0x0000
#define E1000_STATUS 0x0008
#define E1000_EECD   0x0010
#define E1000_EERD   0x0014
#define E1000_ICR    0x00C0
#define E1000_IMS    0x00D0
#define E1000_IMC    0x00D8
#define E1000_RCTL   0x0100
#define E1000_TCTL   0x0400
#define E1000_TIPG   0x0410
#define E1000_RDBAL  0x2800
#define E1000_RDBAH  0x2804
#define E1000_RDLEN  0x2808
#define E1000_RDH    0x2810
#define E1000_RDT    0x2818
#define E1000_TDBAL  0x3800
#define E1000_TDBAH  0x3804
#define E1000_TDLEN  0x3808
#define E1000_TDH    0x3810
#define E1000_TDT    0x3818
#define E1000_MTA    0x5200   /* 128 × 4 bytes */
#define E1000_RAL0   0x5400
#define E1000_RAH0   0x5404

/* CTRL */
#define CTRL_LRST    (1u<<3)
#define CTRL_ASDE    (1u<<5)
#define CTRL_SLU     (1u<<6)
#define CTRL_RST     (1u<<26)

/* RCTL */
#define RCTL_EN      (1u<<1)
#define RCTL_SBP     (1u<<2)
#define RCTL_UPE     (1u<<3)
#define RCTL_MPE     (1u<<4)
#define RCTL_BAM     (1u<<15)  /* accept broadcast */
#define RCTL_BSIZE_2048 0
#define RCTL_SECRC   (1u<<26)

/* TCTL */
#define TCTL_EN      (1u<<1)
#define TCTL_PSP     (1u<<3)
#define TCTL_CT_SHIFT 4
#define TCTL_COLD_SHIFT 12

/* TX descriptor command bits */
#define TDESC_CMD_EOP   0x01
#define TDESC_CMD_IFCS  0x02
#define TDESC_CMD_RS    0x08

/* TX/RX descriptor status */
#define DESC_STATUS_DD  0x01

/* ── Descriptor structures ───────────────────────────────────────────────── */
#define TX_RING_SIZE  32
#define RX_RING_SIZE  32
#define RX_BUF_SIZE   2048

typedef struct __attribute__((packed)) {
    uint64_t addr;
    uint16_t len;
    uint8_t  cso;
    uint8_t  cmd;
    uint8_t  status;
    uint8_t  css;
    uint16_t special;
} tx_desc_t;

typedef struct __attribute__((packed)) {
    uint64_t addr;
    uint16_t len;
    uint16_t checksum;
    uint8_t  status;
    uint8_t  errors;
    uint16_t special;
} rx_desc_t;

/* ── Driver state ────────────────────────────────────────────────────────── */
static volatile uint8_t  *g_mmio;
static tx_desc_t *g_tx_ring;
static rx_desc_t *g_rx_ring;
static uint8_t   *g_tx_bufs[TX_RING_SIZE];
static uint8_t   *g_rx_bufs[RX_RING_SIZE];
static uint16_t   g_tx_tail;
static uint16_t   g_rx_tail;
static uint8_t    g_mac[6];
static int        g_ready;
static e1000_rx_cb_t g_rx_cb;

/* ── MMIO access ─────────────────────────────────────────────────────────── */
static void e_write(uint32_t reg, uint32_t val){
    *((volatile uint32_t*)(g_mmio + reg)) = val;
}
static uint32_t e_read(uint32_t reg){
    return *((volatile uint32_t*)(g_mmio + reg));
}

/* ── EEPROM read (for MAC address) ──────────────────────────────────────── */
static uint16_t eeprom_read(uint8_t addr){
    e_write(E1000_EERD, (1u) | ((uint32_t)addr << 8));
    uint32_t v;
    int tries = 1000;
    while (tries-- > 0) {
        v = e_read(E1000_EERD);
        if (v & (1u << 4)) break;     /* DONE bit */
    }
    return (uint16_t)(v >> 16);
}

/* ── Spin delay ──────────────────────────────────────────────────────────── */
static void e1000_delay(int n){
    while(n--) __asm__ volatile("pause");
}

/* ── PCI scan for 8086:100E ──────────────────────────────────────────────── */
static int pci_find_e1000(uint8_t *out_bus, uint8_t *out_dev){
    for(int bus=0;bus<256;bus++)
        for(int dev=0;dev<32;dev++){
            uint32_t id = pci_read((uint8_t)bus,(uint8_t)dev,0,0);
            if((id&0xFFFF)==0x8086 && ((id>>16)&0xFFFF)==0x100E){
                *out_bus=(uint8_t)bus; *out_dev=(uint8_t)dev; return 1;
            }
        }
    return 0;
}

/* ── Init ────────────────────────────────────────────────────────────────── */
int e1000_init(e1000_rx_cb_t rx_cb){
    g_rx_cb = rx_cb;
    uint8_t bus, dev;
    if(!pci_find_e1000(&bus, &dev)){
        serial_puts("[e1000] not found\n");
        return -1;
    }

    /* Enable bus mastering + MMIO in PCI command */
    uint32_t cmd = pci_read(bus, dev, 0, 0x04);
    pci_write(bus, dev, 0, 0x04, (cmd & ~0xFFFF) | 0x0006);

    /* BAR0: MMIO base — detect 32-bit vs 64-bit BAR type (bits 2:1 of raw BAR) */
    uint32_t bar0_raw = pci_read(bus, dev, 0, 0x10);
    uint32_t bar0     = bar0_raw & ~0xFu;          /* strip type bits            */
    uint64_t phys_mmio;
    if ((bar0_raw & 0x6u) == 0x4u) {
        /* 64-bit BAR: BAR1 holds the upper 32 address bits */
        uint32_t bar1 = pci_read(bus, dev, 0, 0x14);
        phys_mmio = (uint64_t)bar0 | ((uint64_t)bar1 << 32);
    } else {
        /* 32-bit BAR: BAR1 is an independent resource, ignore it */
        phys_mmio = (uint64_t)bar0;
    }

    /* PCI MMIO is not covered by the HHDM — map it explicitly into the kernel
     * page tables at the HHDM-equivalent virtual address (128 KB = 32 pages). */
    uint64_t virt_mmio = (uint64_t)phys_to_virt(phys_mmio);
    for (int _p = 0; _p < 32; _p++)
        vmm_map_page(kernel_pagemap,
                     virt_mmio  + (uint64_t)_p * 4096,
                     phys_mmio  + (uint64_t)_p * 4096,
                     VMM_WRITABLE);   /* supervisor RW, not NX so MMIO works */
    g_mmio = (volatile uint8_t*)virt_mmio;

    /* Reset */
    e_write(E1000_CTRL, e_read(E1000_CTRL) | CTRL_RST);
    e1000_delay(10000);
    while(e_read(E1000_CTRL) & CTRL_RST) e1000_delay(1000);

    /* Link up */
    e_write(E1000_CTRL, e_read(E1000_CTRL) | CTRL_SLU | CTRL_ASDE);

    /* Disable interrupts */
    e_write(E1000_IMC, 0xFFFFFFFFu);
    e_read(E1000_ICR);

    /* Read MAC from EEPROM */
    uint16_t w0 = eeprom_read(0);
    uint16_t w1 = eeprom_read(1);
    uint16_t w2 = eeprom_read(2);
    g_mac[0]=(uint8_t)w0; g_mac[1]=(uint8_t)(w0>>8);
    g_mac[2]=(uint8_t)w1; g_mac[3]=(uint8_t)(w1>>8);
    g_mac[4]=(uint8_t)w2; g_mac[5]=(uint8_t)(w2>>8);

    serial_puts("[e1000] MAC=");
    static const char hex[]="0123456789ABCDEF";
    for(int i=0;i<6;i++){
        char b[3]={hex[g_mac[i]>>4],hex[g_mac[i]&0xF],i<5?':':'\n'};
        serial_puts(b);
    }

    /* ── TX ring ── */
    void *tx_phys = pmm_alloc();
    if(!tx_phys) return -1;
    g_tx_ring = (tx_desc_t*)phys_to_virt((uint64_t)tx_phys);
    for(int i=0;i<TX_RING_SIZE;i++){
        void *bp = pmm_alloc(); if(!bp) return -1;
        g_tx_bufs[i] = (uint8_t*)phys_to_virt((uint64_t)bp);
        g_tx_ring[i].addr   = (uint64_t)bp;
        g_tx_ring[i].status = DESC_STATUS_DD; /* mark done so we can use it */
    }
    e_write(E1000_TDBAL, (uint32_t)((uint64_t)tx_phys & 0xFFFFFFFFu));
    e_write(E1000_TDBAH, (uint32_t)((uint64_t)tx_phys >> 32));
    e_write(E1000_TDLEN, TX_RING_SIZE * sizeof(tx_desc_t));
    e_write(E1000_TDH, 0);
    e_write(E1000_TDT, 0);
    g_tx_tail = 0;
    e_write(E1000_TCTL,
        TCTL_EN | TCTL_PSP |
        (0x10u << TCTL_CT_SHIFT) |
        (0x40u << TCTL_COLD_SHIFT));
    e_write(E1000_TIPG, 0x0060200Au);

    /* ── RX ring ── */
    void *rx_phys = pmm_alloc();
    if(!rx_phys) return -1;
    g_rx_ring = (rx_desc_t*)phys_to_virt((uint64_t)rx_phys);
    for(int i=0;i<RX_RING_SIZE;i++){
        void *bp = pmm_alloc(); if(!bp) return -1;
        g_rx_bufs[i] = (uint8_t*)phys_to_virt((uint64_t)bp);
        g_rx_ring[i].addr   = (uint64_t)bp;
        g_rx_ring[i].status = 0;
    }
    e_write(E1000_RDBAL, (uint32_t)((uint64_t)rx_phys & 0xFFFFFFFFu));
    e_write(E1000_RDBAH, (uint32_t)((uint64_t)rx_phys >> 32));
    e_write(E1000_RDLEN, RX_RING_SIZE * sizeof(rx_desc_t));
    e_write(E1000_RDH, 0);
    e_write(E1000_RDT, RX_RING_SIZE - 1);
    g_rx_tail = 0;

    /* Receive Address (our MAC) */
    uint32_t ral = (uint32_t)g_mac[0]|(uint32_t)g_mac[1]<<8|(uint32_t)g_mac[2]<<16|(uint32_t)g_mac[3]<<24;
    uint32_t rah = (uint32_t)g_mac[4]|(uint32_t)g_mac[5]<<8|(1u<<31);
    e_write(E1000_RAL0, ral);
    e_write(E1000_RAH0, rah);

    /* Clear MTA */
    for(int i=0;i<128;i++) e_write(E1000_MTA + i*4, 0);

    e_write(E1000_RCTL,
        RCTL_EN | RCTL_BAM | RCTL_UPE | RCTL_SECRC |
        RCTL_BSIZE_2048);

    g_ready = 1;
    serial_puts("[e1000] ready\n");
    return 0;
}

/* ── Poll for received packets ───────────────────────────────────────────── */
void e1000_poll(void){
    if(!g_ready) return;
    while(g_rx_ring[g_rx_tail].status & DESC_STATUS_DD){
        uint16_t len = g_rx_ring[g_rx_tail].len;
        if(len > 0 && g_rx_cb)
            g_rx_cb(g_rx_bufs[g_rx_tail], len);
        g_rx_ring[g_rx_tail].status = 0;
        e_write(E1000_RDT, g_rx_tail);
        g_rx_tail = (uint16_t)((g_rx_tail + 1) % RX_RING_SIZE);
    }
}

/* ── Send a frame ────────────────────────────────────────────────────────── */
int e1000_send(const uint8_t *frame, uint16_t len){
    if(!g_ready || len > 1514) return -1;
    /* Wait until descriptor is free */
    int tries = 100000;
    while(!(g_tx_ring[g_tx_tail].status & DESC_STATUS_DD) && tries-- > 0)
        e1000_delay(10);
    if(!(g_tx_ring[g_tx_tail].status & DESC_STATUS_DD)) return -1;

    /* Copy frame into buffer */
    uint8_t *buf = g_tx_bufs[g_tx_tail];
    for(uint16_t i=0;i<len;i++) buf[i]=frame[i];

    g_tx_ring[g_tx_tail].len    = len;
    g_tx_ring[g_tx_tail].cmd    = TDESC_CMD_EOP | TDESC_CMD_IFCS | TDESC_CMD_RS;
    g_tx_ring[g_tx_tail].status = 0;

    uint16_t old = g_tx_tail;
    g_tx_tail = (uint16_t)((g_tx_tail + 1) % TX_RING_SIZE);
    e_write(E1000_TDT, g_tx_tail);
    (void)old;
    return 0;
}

void e1000_get_mac(uint8_t mac[6]){
    for(int i=0;i<6;i++) mac[i]=g_mac[i];
}
int e1000_ready(void){ return g_ready; }
