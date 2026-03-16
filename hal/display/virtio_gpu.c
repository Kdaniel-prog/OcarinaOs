/*
 * hal/virtio_gpu.c — VirtIO-GPU 2D driver
 *
 * Supports VirtIO 1.0 modern PCI transport (MMIO via capability walk)
 * and legacy PCI transport (I/O port BAR0) as fallback.
 *
 * Modern transport register layout (virtio_pci_common_cfg):
 *   +0x00 device_feature_select  +0x04 device_feature
 *   +0x08 driver_feature_select  +0x0C driver_feature
 *   +0x10 msix_config            +0x12 num_queues
 *   +0x14 device_status          +0x15 config_generation
 *   +0x16 queue_select           +0x18 queue_size
 *   +0x1A queue_msix_vector      +0x1C queue_enable
 *   +0x1E queue_notify_off       +0x20 queue_desc_lo
 *   +0x24 queue_desc_hi          +0x28 queue_avail_lo
 *   +0x2C queue_avail_hi         +0x30 queue_used_lo
 *   +0x34 queue_used_hi
 */

#include "virtio_gpu.h"
#include "fb.h"
#include "platform/serial.h"
#include "../kernel/mm/pmm.h"
#include "../kernel/mm/vmm.h"
#include <stdint.h>
#include <stddef.h>

/* ── VirtIO PCI capability types ─────────────────────────────────────────── */
#define VIRTIO_PCI_CAP_COMMON_CFG  1
#define VIRTIO_PCI_CAP_NOTIFY_CFG  2
#define VIRTIO_PCI_CAP_ISR_CFG     3
#define VIRTIO_PCI_CAP_DEVICE_CFG  4

/* ── Modern common_cfg register offsets ──────────────────────────────────── */
#define VCFG_DEVICE_FEAT_SEL   0x00
#define VCFG_DEVICE_FEAT       0x04
#define VCFG_DRIVER_FEAT_SEL   0x08
#define VCFG_DRIVER_FEAT       0x0C
#define VCFG_MSIX_CONFIG       0x10
#define VCFG_NUM_QUEUES        0x12
#define VCFG_DEVICE_STATUS     0x14
#define VCFG_CONFIG_GEN        0x15
#define VCFG_QUEUE_SELECT      0x16
#define VCFG_QUEUE_SIZE        0x18
#define VCFG_QUEUE_MSIX        0x1A
#define VCFG_QUEUE_ENABLE      0x1C
#define VCFG_QUEUE_NOTIFY_OFF  0x1E
#define VCFG_QUEUE_DESC_LO     0x20
#define VCFG_QUEUE_DESC_HI     0x24
#define VCFG_QUEUE_AVAIL_LO    0x28
#define VCFG_QUEUE_AVAIL_HI    0x2C
#define VCFG_QUEUE_USED_LO     0x30
#define VCFG_QUEUE_USED_HI     0x34

/* ── Legacy register offsets (I/O port from BAR0) ────────────────────────── */
#define LEG_HOST_FEAT   0
#define LEG_GUEST_FEAT  4
#define LEG_QUEUE_PFN   8
#define LEG_QUEUE_SIZE  12
#define LEG_QUEUE_SEL   14
#define LEG_QUEUE_NOTI  16
#define LEG_STATUS      18
#define LEG_ISR         19

/* ── VirtIO device status bits ───────────────────────────────────────────── */
#define VSTAT_RESET      0
#define VSTAT_ACK        1
#define VSTAT_DRIVER     2
#define VSTAT_DRIVER_OK  4
#define VSTAT_FEAT_OK    8

/* ── Virtqueue structures ────────────────────────────────────────────────── */
#define VRING_DESC_F_NEXT  1
#define VRING_DESC_F_WRITE 2
#define QUEUE_SIZE         64

typedef struct __attribute__((packed)) {
    uint64_t addr; uint32_t len; uint16_t flags; uint16_t next;
} virtq_desc_t;
typedef struct __attribute__((packed)) {
    uint16_t flags; uint16_t idx; uint16_t ring[QUEUE_SIZE];
} virtq_avail_t;
typedef struct __attribute__((packed)) {
    uint32_t id; uint32_t len;
} virtq_used_elem_t;
typedef struct __attribute__((packed)) {
    uint16_t flags; uint16_t idx; virtq_used_elem_t ring[QUEUE_SIZE];
} virtq_used_t;

/* ── VirtIO-GPU commands ─────────────────────────────────────────────────── */
#define VGPU_CMD_RESOURCE_CREATE_2D      0x0101
#define VGPU_CMD_SET_SCANOUT             0x0103
#define VGPU_CMD_RESOURCE_FLUSH          0x0104
#define VGPU_CMD_TRANSFER_TO_HOST_2D     0x0105
#define VGPU_CMD_RESOURCE_ATTACH_BACKING 0x0106
#define VGPU_CMD_UPDATE_CURSOR           0x0300
#define VGPU_CMD_MOVE_CURSOR             0x0301
#define VGPU_RESP_OK_NODATA              0x1100
#define VGPU_FMT_B8G8R8X8_UNORM         2
#define VGPU_FMT_B8G8R8A8_UNORM         1   /* cursor needs real alpha channel */

typedef struct __attribute__((packed)) {
    uint32_t type,flags; uint64_t fence_id; uint32_t ctx_id,padding;
} vgpu_hdr_t;
typedef struct __attribute__((packed)) {
    vgpu_hdr_t hdr; uint32_t resource_id,format,width,height;
} vgpu_create2d_t;
typedef struct __attribute__((packed)) {
    vgpu_hdr_t hdr; uint32_t resource_id,nr_entries;
} vgpu_attach_hdr_t;
typedef struct __attribute__((packed)) {
    uint64_t addr; uint32_t length,padding;
} vgpu_mem_entry_t;
typedef struct __attribute__((packed)) {
    uint32_t x,y,width,height;
} vgpu_rect_t;
typedef struct __attribute__((packed)) {
    vgpu_hdr_t hdr; vgpu_rect_t r; uint32_t scanout_id,resource_id;
} vgpu_set_scanout_t;
typedef struct __attribute__((packed)) {
    vgpu_hdr_t hdr; vgpu_rect_t r; uint64_t offset; uint32_t resource_id,padding;
} vgpu_transfer_t;
typedef struct __attribute__((packed)) {
    vgpu_hdr_t hdr; vgpu_rect_t r; uint32_t resource_id,padding;
} vgpu_flush_t;
typedef struct __attribute__((packed)) {
    vgpu_hdr_t hdr;
    struct { uint32_t scanout_id; int32_t x,y; } pos;
    uint32_t resource_id,hot_x,hot_y,padding;
} vgpu_cursor_cmd_t;

/* ── Port I/O ────────────────────────────────────────────────────────────── */
static inline void     _outb(uint16_t p,uint8_t  v){__asm__ volatile("outb %0,%1"::"a"(v),"Nd"(p));}
static inline void     _outw(uint16_t p,uint16_t v){__asm__ volatile("outw %0,%1"::"a"(v),"Nd"(p));}
static inline void     _outl(uint16_t p,uint32_t v){__asm__ volatile("outl %0,%1"::"a"(v),"Nd"(p));}
static inline uint16_t _inw (uint16_t p){uint16_t v;__asm__ volatile("inw %1,%0":"=a"(v):"Nd"(p));return v;}
static inline uint32_t _inl (uint16_t p){uint32_t v;__asm__ volatile("inl %1,%0":"=a"(v):"Nd"(p));return v;}
#define MFB __asm__ volatile("mfence":::"memory")

/* ── PCI ─────────────────────────────────────────────────────────────────── */
#define PCI_CFG_ADDR 0xCF8
#define PCI_CFG_DATA 0xCFC

static uint32_t pci_read32(uint8_t bus,uint8_t dev,uint8_t fn,uint8_t off){
    _outl(PCI_CFG_ADDR,0x80000000u|((uint32_t)bus<<16)|((uint32_t)dev<<11)|((uint32_t)fn<<8)|(off&0xFC));
    return _inl(PCI_CFG_DATA);
}
static uint8_t pci_read8(uint8_t bus,uint8_t dev,uint8_t fn,uint8_t off){
    uint32_t v=pci_read32(bus,dev,fn,(uint8_t)(off&0xFC));
    return (uint8_t)(v>>((off&3)*8));
}
static void pci_write32(uint8_t bus,uint8_t dev,uint8_t fn,uint8_t off,uint32_t v){
    _outl(PCI_CFG_ADDR,0x80000000u|((uint32_t)bus<<16)|((uint32_t)dev<<11)|((uint32_t)fn<<8)|(off&0xFC));
    _outl(PCI_CFG_DATA,v);
}

static void print_hex32(uint32_t v){
    char buf[9]; buf[8]=0;
    for(int i=7;i>=0;i--){int n=v&0xF;buf[i]=n<10?'0'+n:'a'+n-10;v>>=4;}
    serial_puts(buf);
}

/* ── Driver state ─────────────────────────────────────────────────────────── */
static int      g_active  = 0;
static int      g_modern  = 0;   /* 1=modern MMIO, 0=legacy I/O */
static int      g_width   = 0;
static int      g_height  = 0;
static uint64_t g_fb_phys = 0;

/* Modern transport */
static volatile uint8_t *g_common_cfg  = NULL;  /* VIRTIO_PCI_CAP_COMMON_CFG */
static volatile uint8_t *g_notify_base = NULL;  /* VIRTIO_PCI_CAP_NOTIFY_CFG */
static uint32_t           g_notify_mul = 0;     /* notify_off_multiplier */
/* BAR base addresses (up to 6) */
static volatile uint8_t  *g_bars[6]    = {NULL};

/* Legacy transport */
static uint16_t g_iobase = 0;

/* Virtqueues */
static virtq_desc_t  *g_desc  = NULL;
static virtq_avail_t *g_avail = NULL;
static virtq_used_t  *g_used  = NULL;
static uint16_t       g_avail_idx=0, g_used_idx=0;
static uint16_t       g_notify_off_q0=0;

static virtq_desc_t  *g_cq_desc  = NULL;
static virtq_avail_t *g_cq_avail = NULL;
static virtq_used_t  *g_cq_used  = NULL;
static uint16_t       g_cq_avail_idx=0, g_cq_used_idx=0;
static uint16_t       g_notify_off_q1=0;
static int            g_cursor_active=0;

/* Cmd/resp buffers */
static uint8_t *g_cmd_virt=NULL, *g_resp_virt=NULL;
static uint64_t g_cmd_phys=0,     g_resp_phys=0;
static uint8_t *g_cur_cmd_virt=NULL, *g_cur_resp_virt=NULL;
static uint64_t g_cur_cmd_phys=0,     g_cur_resp_phys=0;
static uint8_t *g_cur_pix_virt=NULL;
static uint64_t g_cur_pix_phys=0;

/* ── Modern register accessors ───────────────────────────────────────────── */
static inline void     cfg_w8 (uint32_t off,uint8_t  v){MFB;g_common_cfg[off]=v;MFB;}
static inline void     cfg_w16(uint32_t off,uint16_t v){MFB;*(volatile uint16_t*)(g_common_cfg+off)=v;MFB;}
static inline void     cfg_w32(uint32_t off,uint32_t v){MFB;*(volatile uint32_t*)(g_common_cfg+off)=v;MFB;}
static inline uint8_t  cfg_r8 (uint32_t off){MFB;return g_common_cfg[off];}
static inline uint16_t cfg_r16(uint32_t off){MFB;return *(volatile uint16_t*)(g_common_cfg+off);}

/* Legacy register accessors */
static inline void     leg_w8 (uint32_t off,uint8_t  v){_outb((uint16_t)(g_iobase+off),v);}
static inline void     leg_w16(uint32_t off,uint16_t v){_outw((uint16_t)(g_iobase+off),v);}
static inline void     leg_w32(uint32_t off,uint32_t v){_outl((uint16_t)(g_iobase+off),v);}
static inline uint16_t leg_r16(uint32_t off){return _inw((uint16_t)(g_iobase+off));}

/* ── PCI capability walk ─────────────────────────────────────────────────── */
static int walk_caps(uint8_t bus, uint8_t dev) {
    uint32_t sts = pci_read32(bus,dev,0,0x04);
    if (!((sts>>16)&0x10)) return 0;

    uint8_t cap_ptr = pci_read8(bus,dev,0,0x34) & 0xFC;
    int found_common=0, found_notify=0;
    serial_puts("[VGPU] cap_ptr=0x");
    { char b[3]; uint8_t v=cap_ptr;
      b[0]="0123456789abcdef"[v>>4];
      b[1]="0123456789abcdef"[v&0xF]; b[2]=0; serial_puts(b); }
    serial_puts("\n");

    while (cap_ptr >= 0x40) {
        uint32_t dw0 = pci_read32(bus,dev,0,cap_ptr);
        uint8_t  cap_id   = (uint8_t)(dw0 & 0xFF);
        uint8_t  cap_next = (uint8_t)((dw0>>8)&0xFF);
        uint8_t  cfg_type = (uint8_t)((dw0>>24)&0xFF);

        serial_puts("[VGPU] cap id=");
        { char b[3]; b[0]="0123456789abcdef"[cap_id>>4]; b[1]="0123456789abcdef"[cap_id&0xF]; b[2]=0; serial_puts(b); }
        serial_puts(" next=");
        { char b[3]; b[0]="0123456789abcdef"[cap_next>>4]; b[1]="0123456789abcdef"[cap_next&0xF]; b[2]=0; serial_puts(b); }
        serial_puts(" type=");
        { char b[3]; b[0]="0123456789abcdef"[cfg_type>>4]; b[1]="0123456789abcdef"[cfg_type&0xF]; b[2]=0; serial_puts(b); }
        serial_puts("\n");
        if (cap_id == 0x09) {
            uint32_t dw1    = pci_read32(bus,dev,0,(uint8_t)(cap_ptr+4));
            uint8_t  bar    = (uint8_t)(dw1 & 0xFF);
            uint32_t offset = pci_read32(bus,dev,0,(uint8_t)(cap_ptr+8));

            serial_puts("[VGPU]  -> bar=");
            { char c[2]; c[0]='0'+bar; c[1]=0; serial_puts(c); }
            serial_puts(" off=0x"); print_hex32(offset);
            serial_puts(" bars[bar]=");
            serial_puts(g_bars[bar] ? "OK" : "NULL");
            serial_puts("\n");

            if (bar < 6 && g_bars[bar]) {
                volatile uint8_t *base = g_bars[bar] + offset;
                if (cfg_type == VIRTIO_PCI_CAP_COMMON_CFG && !found_common) {
                    g_common_cfg = base;
                    found_common = 1;
                    serial_puts("[VGPU] common_cfg at bar");
                    { char c[2]; c[0]='0'+bar; c[1]=0; serial_puts(c); }
                    serial_puts("+0x"); print_hex32(offset); serial_puts("\n");
                }
                if (cfg_type == VIRTIO_PCI_CAP_NOTIFY_CFG && !found_notify) {
                    g_notify_base = base;
                    g_notify_mul = pci_read32(bus,dev,0,(uint8_t)(cap_ptr+16));
                    found_notify = 1;
                    serial_puts("[VGPU] notify_cfg at bar");
                    { char c[2]; c[0]='0'+bar; c[1]=0; serial_puts(c); }
                    serial_puts("+0x"); print_hex32(offset);
                    serial_puts(" mul="); print_hex32(g_notify_mul); serial_puts("\n");
                }
            }
        }
        cap_ptr = cap_next & 0xFC;
    }
    return found_common;
}

/* ── BAR mapping ─────────────────────────────────────────────────────────── */
extern uint64_t vmm_map_mmio(uint64_t phys, uint64_t size);

static uint64_t mmio_map(uint64_t phys, uint64_t size) {
    return vmm_map_mmio(phys, size);
}

static void map_bars(uint8_t bus, uint8_t dev) {
    for (int i=0;i<6;i++){
        uint32_t v=pci_read32(bus,dev,0,(uint8_t)(0x10+i*4));
        serial_puts("[VGPU] raw"); { char c[2]; c[0]='0'+i; c[1]=0; serial_puts(c); }
        serial_puts("=0x"); print_hex32(v); serial_puts("\n");
    }
    int bi=0;
    while(bi<6){
        uint32_t lo=pci_read32(bus,dev,0,(uint8_t)(0x10+bi*4));
        if(lo&1){bi++;continue;}
        int is64=(((lo>>1)&3)==2);
        uint64_t phys;
        if(is64&&bi<5){
            uint32_t hi=pci_read32(bus,dev,0,(uint8_t)(0x10+(bi+1)*4));
            phys=(lo&0xFFFFFFF0u)|((uint64_t)hi<<32);
        } else {
            phys=lo&0xFFFFFFF0u;
        }
        if(phys){
            uint64_t virt = mmio_map(phys, 0x40000);
            g_bars[bi]=(volatile uint8_t*)virt;
            serial_puts("[VGPU] mapped BAR"); { char c[2]; c[0]='0'+bi; c[1]=0; serial_puts(c); }
            serial_puts("=0x"); print_hex32((uint32_t)(phys>>32));
            print_hex32((uint32_t)phys); serial_puts("\n");
        }
        bi+=is64?2:1;
    }
}

/* ── Modern queue setup ──────────────────────────────────────────────────── */
static int modern_setup_queue(int qidx,
                               virtq_desc_t **desc, virtq_avail_t **avail,
                               virtq_used_t **used, uint16_t *notify_off_out) {
    cfg_w16(VCFG_QUEUE_SELECT,(uint16_t)qidx);
    uint16_t qsz = cfg_r16(VCFG_QUEUE_SIZE);
    if (qsz==0){serial_puts("[VGPU] Queue empty.\n");return 0;}
    if (qsz>QUEUE_SIZE) qsz=QUEUE_SIZE;

    void *d_phys = pmm_alloc_contiguous(1);
    void *a_phys = pmm_alloc_contiguous(1);
    void *u_phys = pmm_alloc_contiguous(1);
    if (!d_phys||!a_phys||!u_phys){serial_puts("[VGPU] OOM queue.\n");return 0;}

    uint8_t *dv=(uint8_t*)phys_to_virt((uint64_t)d_phys);
    uint8_t *av=(uint8_t*)phys_to_virt((uint64_t)a_phys);
    uint8_t *uv=(uint8_t*)phys_to_virt((uint64_t)u_phys);
    for(int i=0;i<4096;i++){dv[i]=0;av[i]=0;uv[i]=0;}

    *desc  = (virtq_desc_t  *)dv;
    *avail = (virtq_avail_t *)av;
    *used  = (virtq_used_t  *)uv;

    *notify_off_out = cfg_r16(VCFG_QUEUE_NOTIFY_OFF);

    cfg_w16(VCFG_QUEUE_SIZE,(uint16_t)qsz);
    cfg_w16(VCFG_QUEUE_MSIX,0xFFFF);
    cfg_w32(VCFG_QUEUE_DESC_LO, (uint32_t)(uint64_t)d_phys);
    cfg_w32(VCFG_QUEUE_DESC_HI, (uint32_t)((uint64_t)d_phys>>32));
    cfg_w32(VCFG_QUEUE_AVAIL_LO,(uint32_t)(uint64_t)a_phys);
    cfg_w32(VCFG_QUEUE_AVAIL_HI,(uint32_t)((uint64_t)a_phys>>32));
    cfg_w32(VCFG_QUEUE_USED_LO, (uint32_t)(uint64_t)u_phys);
    cfg_w32(VCFG_QUEUE_USED_HI, (uint32_t)((uint64_t)u_phys>>32));
    cfg_w16(VCFG_QUEUE_ENABLE,1);
    return 1;
}

/* ── Legacy queue setup ──────────────────────────────────────────────────── */
static int legacy_setup_queue(int qidx,
                               virtq_desc_t **desc, virtq_avail_t **avail,
                               virtq_used_t **used) {
    leg_w16(LEG_QUEUE_SEL,(uint16_t)qidx);
    uint16_t qsz=leg_r16(LEG_QUEUE_SIZE);
    if (qsz==0){serial_puts("[VGPU] Legacy queue empty.\n");return 0;}
    if (qsz>QUEUE_SIZE) qsz=QUEUE_SIZE;

    void *q_phys=pmm_alloc_contiguous(2);
    if (!q_phys){serial_puts("[VGPU] OOM.\n");return 0;}
    uint8_t *q=(uint8_t*)phys_to_virt((uint64_t)q_phys);
    for(int i=0;i<8192;i++) q[i]=0;
    *desc  =(virtq_desc_t  *)(q);
    *avail =(virtq_avail_t *)(q+(uint64_t)qsz*16);
    *used  =(virtq_used_t  *)(q+4096);
    leg_w32(LEG_QUEUE_PFN,(uint32_t)((uint64_t)q_phys/4096));
    return 1;
}

/* ── Notify queue ────────────────────────────────────────────────────────── */
static void notify_queue(int qidx, uint16_t notify_off) {
    if (g_modern && g_notify_base) {
        uint32_t byte_off = (uint32_t)notify_off * g_notify_mul;
        volatile uint16_t *nreg = (volatile uint16_t*)(g_notify_base + byte_off);
        MFB; *nreg = (uint16_t)qidx; MFB;
    } else {
        leg_w16(LEG_QUEUE_NOTI,(uint16_t)qidx);
    }
}

/* ── Submit via controlq ─────────────────────────────────────────────────── */
static int vgpu_submit(uint64_t cmd_phys,uint32_t cmd_len,
                       uint64_t resp_phys,uint32_t resp_len) {
    g_desc[0].addr=cmd_phys;  g_desc[0].len=cmd_len;
    g_desc[0].flags=VRING_DESC_F_NEXT; g_desc[0].next=1;
    g_desc[1].addr=resp_phys; g_desc[1].len=resp_len;
    g_desc[1].flags=VRING_DESC_F_WRITE; g_desc[1].next=0;
    uint16_t slot=g_avail_idx%QUEUE_SIZE;
    g_avail->ring[slot]=0; MFB;
    g_avail->idx=++g_avail_idx; MFB;
    notify_queue(0,g_notify_off_q0);
    uint32_t t=20000000;
    while(g_used->idx==g_used_idx&&--t) __asm__ volatile("pause");
    if(!t){serial_puts("[VGPU] Timeout.\n");return 0;}
    g_used_idx=g_used->idx;
    return 1;
}

static int vgpu_send(const void *cmd,uint32_t clen,void *resp,uint32_t rlen) {
    const uint8_t *s=(const uint8_t*)cmd;
    for(uint32_t i=0;i<clen;i++) g_cmd_virt[i]=s[i];
    if(!vgpu_submit(g_cmd_phys,clen,g_resp_phys,rlen)) return 0;
    if(resp){uint8_t*d=(uint8_t*)resp;for(uint32_t i=0;i<rlen;i++)d[i]=g_resp_virt[i];}
    return 1;
}

/* ── Submit via cursorq ──────────────────────────────────────────────────── */
static int cursorq_submit(uint64_t cp,uint32_t cl,uint64_t rp,uint32_t rl) {
    g_cq_desc[0].addr=cp;  g_cq_desc[0].len=cl;
    g_cq_desc[0].flags=VRING_DESC_F_NEXT; g_cq_desc[0].next=1;
    g_cq_desc[1].addr=rp;  g_cq_desc[1].len=rl;
    g_cq_desc[1].flags=VRING_DESC_F_WRITE; g_cq_desc[1].next=0;
    uint16_t slot=g_cq_avail_idx%QUEUE_SIZE;
    g_cq_avail->ring[slot]=0; MFB;
    g_cq_avail->idx=++g_cq_avail_idx; MFB;
    notify_queue(1,g_notify_off_q1);
    uint32_t t=20000000;
    while(g_cq_used->idx==g_cq_used_idx&&--t) __asm__ volatile("pause");
    if(!t){serial_puts("[VGPU] Cursor timeout.\n");return 0;}
    g_cq_used_idx=g_cq_used->idx;
    return 1;
}

static int cursor_send(const void *cmd,uint32_t cmd_len) {
    const uint8_t *s=(const uint8_t*)cmd;
    for(uint32_t i=0;i<cmd_len;i++) g_cur_cmd_virt[i]=s[i];
    return cursorq_submit(g_cur_cmd_phys,cmd_len,
                          g_cur_resp_phys,(uint32_t)sizeof(vgpu_hdr_t));
}

/* ── Public: init ────────────────────────────────────────────────────────── */
int virtio_gpu_init(void) {
    g_width  = (int)fb_get_width();
    g_height = (int)fb_get_height();
    g_fb_phys = virt_to_phys(fb_get_base());

    uint8_t found_bus=0, found_dev=0;
    int found=0;
    for(uint32_t bus=0;bus<8&&!found;bus++) {
        for(uint32_t dev=0;dev<32&&!found;dev++) {
            uint32_t id=pci_read32((uint8_t)bus,(uint8_t)dev,0,0);
            if((id&0xFFFF)!=0x1AF4) continue;
            if(((id>>16)&0xFFFF)!=0x1050) continue;
            found_bus=(uint8_t)bus; found_dev=(uint8_t)dev; found=1;
        }
    }
    if(!found){serial_puts("[VGPU] Not found.\n");return 0;}

    uint32_t cmd=pci_read32(found_bus,found_dev,0,4);
    pci_write32(found_bus,found_dev,0,4,cmd|0x7);

    map_bars(found_bus,found_dev);
    if(walk_caps(found_bus,found_dev)) {
        g_modern=1;
        serial_puts("[VGPU] Modern transport.\n");

        cfg_w8(VCFG_DEVICE_STATUS,VSTAT_RESET);
        for(volatile int i=0;i<1000;i++);
        cfg_w8(VCFG_DEVICE_STATUS,(uint8_t)(VSTAT_ACK|VSTAT_DRIVER));
        cfg_w32(VCFG_DRIVER_FEAT_SEL,0); cfg_w32(VCFG_DRIVER_FEAT,0);
        cfg_w32(VCFG_DRIVER_FEAT_SEL,1); cfg_w32(VCFG_DRIVER_FEAT,0);
        cfg_w8(VCFG_DEVICE_STATUS,(uint8_t)(VSTAT_ACK|VSTAT_DRIVER|VSTAT_FEAT_OK));
        uint8_t s=cfg_r8(VCFG_DEVICE_STATUS);
        if(!(s&VSTAT_FEAT_OK)){serial_puts("[VGPU] FEAT_OK rejected.\n");return 0;}

        if(!modern_setup_queue(0,&g_desc,&g_avail,&g_used,&g_notify_off_q0)) return 0;
        modern_setup_queue(1,&g_cq_desc,&g_cq_avail,&g_cq_used,&g_notify_off_q1);

        cfg_w8(VCFG_DEVICE_STATUS,(uint8_t)(VSTAT_ACK|VSTAT_DRIVER|VSTAT_FEAT_OK|VSTAT_DRIVER_OK));
        serial_puts("[VGPU] Modern init OK.\n");
    } else {
        for(int bi=0;bi<6;bi++) {
            uint32_t bar=pci_read32(found_bus,found_dev,0,(uint8_t)(0x10+bi*4));
            if((bar&1)&&(bar&~0x3u)){
                g_iobase=(uint16_t)(bar&~0x3u); g_modern=0;
                serial_puts("[VGPU] Legacy I/O at 0x");
                { char b[5]; uint16_t v=g_iobase;
                  for(int i=3;i>=0;i--){int n=v&0xF;b[i]=n<10?'0'+n:'a'+n-10;v>>=4;}
                  b[4]=0; serial_puts(b); }
                serial_puts("\n"); break;
            }
        }
        if(!g_iobase){serial_puts("[VGPU] No transport.\n");return 0;}
        leg_w8(LEG_STATUS,VSTAT_RESET);
        leg_w8(LEG_STATUS,(uint8_t)(VSTAT_ACK|VSTAT_DRIVER));
        leg_w32(LEG_HOST_FEAT,0);
        if(!legacy_setup_queue(0,&g_desc,&g_avail,&g_used)) return 0;
        legacy_setup_queue(1,&g_cq_desc,&g_cq_avail,&g_cq_used);
        leg_w8(LEG_STATUS,(uint8_t)(VSTAT_ACK|VSTAT_DRIVER|VSTAT_DRIVER_OK));
    }

    void *buf=pmm_alloc_contiguous(2);
    if(!buf){serial_puts("[VGPU] OOM.\n");return 0;}
    g_cmd_phys=(uint64_t)buf; g_resp_phys=g_cmd_phys+4096;
    g_cmd_virt=(uint8_t*)phys_to_virt(g_cmd_phys);
    g_resp_virt=(uint8_t*)phys_to_virt(g_resp_phys);
    for(int i=0;i<8192;i++) g_cmd_virt[i]=0;

    vgpu_hdr_t resp={0};

    /* RESOURCE_CREATE_2D */
    {vgpu_create2d_t c={0};c.hdr.type=VGPU_CMD_RESOURCE_CREATE_2D;
     c.resource_id=1;c.format=VGPU_FMT_B8G8R8X8_UNORM;
     c.width=(uint32_t)g_width;c.height=(uint32_t)g_height;
     if(!vgpu_send(&c,sizeof(c),&resp,sizeof(resp)))return 0;
     if(resp.type!=VGPU_RESP_OK_NODATA){serial_puts("[VGPU] CREATE_2D fail.\n");return 0;}}

    /* RESOURCE_ATTACH_BACKING */
    {vgpu_attach_hdr_t*ah=(vgpu_attach_hdr_t*)g_cmd_virt;
     ah->hdr.type=VGPU_CMD_RESOURCE_ATTACH_BACKING;
     ah->hdr.flags=ah->hdr.fence_id=ah->hdr.ctx_id=ah->hdr.padding=0;
     ah->resource_id=1;ah->nr_entries=1;
     vgpu_mem_entry_t*me=(vgpu_mem_entry_t*)(g_cmd_virt+sizeof(vgpu_attach_hdr_t));
     me->addr=g_fb_phys;me->length=(uint32_t)((uint64_t)g_width*g_height*4);me->padding=0;
     uint32_t t=(uint32_t)(sizeof(vgpu_attach_hdr_t)+sizeof(vgpu_mem_entry_t));
     if(!vgpu_submit(g_cmd_phys,t,g_resp_phys,(uint32_t)sizeof(vgpu_hdr_t)))return 0;
     if(((vgpu_hdr_t*)g_resp_virt)->type!=VGPU_RESP_OK_NODATA){serial_puts("[VGPU] ATTACH fail.\n");return 0;}}

    /* SET_SCANOUT */
    {vgpu_set_scanout_t c={0};c.hdr.type=VGPU_CMD_SET_SCANOUT;
     c.r.width=(uint32_t)g_width;c.r.height=(uint32_t)g_height;
     c.scanout_id=0;c.resource_id=1;
     if(!vgpu_send(&c,sizeof(c),&resp,sizeof(resp)))return 0;
     if(resp.type!=VGPU_RESP_OK_NODATA){serial_puts("[VGPU] SCANOUT fail.\n");return 0;}}

    g_active=1;
    serial_puts("[VGPU] VirtIO-GPU ready.\n");
    return 1;
}

int virtio_gpu_active(void){return g_active;}

/* ── Cursor ──────────────────────────────────────────────────────────────── */
#define CUR_W 64
#define CUR_H 64
static const uint8_t s_arrow[19][12]={
    {1,0,0,0,0,0,0,0,0,0,0,0},{1,1,0,0,0,0,0,0,0,0,0,0},
    {1,2,1,0,0,0,0,0,0,0,0,0},{1,2,2,1,0,0,0,0,0,0,0,0},
    {1,2,2,2,1,0,0,0,0,0,0,0},{1,2,2,2,2,1,0,0,0,0,0,0},
    {1,2,2,2,2,2,1,0,0,0,0,0},{1,2,2,2,2,2,2,1,0,0,0,0},
    {1,2,2,2,2,2,2,2,1,0,0,0},{1,2,2,2,2,2,1,1,1,0,0,0},
    {1,2,2,1,2,2,1,0,0,0,0,0},{1,2,1,0,1,2,2,1,0,0,0,0},
    {1,1,0,0,1,2,2,1,0,0,0,0},{0,0,0,0,0,1,2,2,1,0,0,0},
    {0,0,0,0,0,1,2,2,1,0,0,0},{0,0,0,0,0,0,1,2,2,1,0,0},
    {0,0,0,0,0,0,1,2,2,1,0,0},{0,0,0,0,0,0,0,1,1,0,0,0},
    {0,0,0,0,0,0,0,0,0,0,0,0},
};

int virtio_gpu_cursor_init(void) {
    if(!g_active||!g_cq_desc){serial_puts("[VGPU] No cursorq.\n");return 0;}

    void*pp=pmm_alloc_contiguous(4);
    if(!pp){serial_puts("[VGPU] OOM cursor.\n");return 0;}
    g_cur_pix_phys=(uint64_t)pp;
    g_cur_pix_virt=(uint8_t*)phys_to_virt(g_cur_pix_phys);
    for(int i=0;i<16384;i++) g_cur_pix_virt[i]=0;

    void*cb=pmm_alloc_contiguous(2);
    if(!cb){serial_puts("[VGPU] OOM cursor bufs.\n");return 0;}
    g_cur_cmd_phys=(uint64_t)cb; g_cur_resp_phys=g_cur_cmd_phys+4096;
    g_cur_cmd_virt=(uint8_t*)phys_to_virt(g_cur_cmd_phys);
    g_cur_resp_virt=(uint8_t*)phys_to_virt(g_cur_resp_phys);
    for(int i=0;i<8192;i++) g_cur_cmd_virt[i]=0;

    /* RESOURCE_CREATE_2D for cursor (id=2) — must use B8G8R8A8 (format 1),
     * not B8G8R8X8 (format 2).  With X8 the alpha channel is ignored and the
     * entire 64×64 tile is opaque black, hiding the arrow shape completely. */
    {vgpu_create2d_t c={0};c.hdr.type=VGPU_CMD_RESOURCE_CREATE_2D;
     c.resource_id=2;c.format=VGPU_FMT_B8G8R8A8_UNORM;c.width=CUR_W;c.height=CUR_H;
     vgpu_hdr_t r={0};
     if(!vgpu_send(&c,sizeof(c),&r,sizeof(r)))return 0;
     if(r.type!=VGPU_RESP_OK_NODATA){serial_puts("[VGPU] Cursor create fail.\n");return 0;}}

    /* RESOURCE_ATTACH_BACKING for cursor */
    {vgpu_attach_hdr_t*ah=(vgpu_attach_hdr_t*)g_cmd_virt;
     ah->hdr.type=VGPU_CMD_RESOURCE_ATTACH_BACKING;
     ah->hdr.flags=ah->hdr.fence_id=ah->hdr.ctx_id=ah->hdr.padding=0;
     ah->resource_id=2;ah->nr_entries=1;
     vgpu_mem_entry_t*me=(vgpu_mem_entry_t*)(g_cmd_virt+sizeof(vgpu_attach_hdr_t));
     me->addr=g_cur_pix_phys;me->length=CUR_W*CUR_H*4;me->padding=0;
     uint32_t t=(uint32_t)(sizeof(vgpu_attach_hdr_t)+sizeof(vgpu_mem_entry_t));
     if(!vgpu_submit(g_cmd_phys,t,g_resp_phys,(uint32_t)sizeof(vgpu_hdr_t)))return 0;
     if(((vgpu_hdr_t*)g_resp_virt)->type!=VGPU_RESP_OK_NODATA){serial_puts("[VGPU] Cursor attach fail.\n");return 0;}}

    /* Draw arrow into pixel buffer.
     * Format is B8G8R8A8 (little-endian uint32 = 0xAABBGGRR... wait:
     * VirtIO GPU B8G8R8A8 stores bytes as B,G,R,A in memory, so as a
     * uint32 on a little-endian host: bits[31:24]=A, [23:16]=R, [15:8]=G, [7:0]=B
     * i.e. 0xAARRGGBB in the uint32 value.
     * Transparent = 0x00000000, white outline = 0xFFFFFFFF, dark fill = 0xFF222222 */
    uint32_t *px=(uint32_t*)g_cur_pix_virt;
    for(int i=0;i<CUR_W*CUR_H;i++) px[i]=0x00000000u;  /* fully transparent */
    for(int r=0;r<19;r++) for(int c=0;c<12;c++){
        if(s_arrow[r][c]==1) px[r*CUR_W+c]=0xFFFFFFFFu; /* opaque white    */
        else if(s_arrow[r][c]==2) px[r*CUR_W+c]=0xFF222222u; /* opaque dark */
    }

    /*
     * FIX: set g_cursor_active=1 BEFORE issuing GPU commands so the
     * guard checks inside cursor_send pass.  Then do TRANSFER + UPDATE_CURSOR
     * directly here rather than going through cursor_set_image, which would
     * skip UPDATE_CURSOR because g_cursor_active was still 0 on the old path.
     */
    g_cursor_active = 1;

    /* Upload pixel data to the device resource */
    {vgpu_transfer_t c={0};c.hdr.type=VGPU_CMD_TRANSFER_TO_HOST_2D;
     c.r.width=CUR_W;c.r.height=CUR_H;c.offset=0;c.resource_id=2;
     vgpu_hdr_t r={0};vgpu_send(&c,sizeof(c),&r,sizeof(r));}

    /* Tell the scanout to use resource 2 as the hardware cursor */
    {vgpu_cursor_cmd_t c={0};c.hdr.type=VGPU_CMD_UPDATE_CURSOR;
     c.pos.scanout_id=0;c.pos.x=0;c.pos.y=0;
     c.resource_id=2;c.hot_x=0;c.hot_y=0;
     cursor_send(&c,sizeof(c));}

    /* QEMU won't show the cursor until at least one MOVE_CURSOR has been
     * processed, even at (0,0). Fire one now so it's visible immediately,
     * before the event loop starts moving it via PS/2 reports. */
    {vgpu_cursor_cmd_t c={0};c.hdr.type=VGPU_CMD_MOVE_CURSOR;
     c.pos.scanout_id=0;c.pos.x=0;c.pos.y=0;c.resource_id=2;
     cursor_send(&c,sizeof(c));}

    serial_puts("[VGPU] Hardware cursor initialized.\n");
    return 1;
}

void virtio_gpu_cursor_move(int x,int y) {
    if(!g_cursor_active||!g_active) return;
    vgpu_cursor_cmd_t c={0};
    c.hdr.type=VGPU_CMD_MOVE_CURSOR;
    c.pos.scanout_id=0;c.pos.x=x;c.pos.y=y;c.resource_id=2;
    cursor_send(&c,sizeof(c));
}

void virtio_gpu_cursor_set_image(const uint32_t *pixels) {
    if(!g_active||!g_cur_pix_virt||!pixels) return;
    const uint8_t *s=(const uint8_t*)pixels;
    for(uint32_t i=0;i<CUR_W*CUR_H*4;i++) g_cur_pix_virt[i]=s[i];
    {vgpu_transfer_t c={0};c.hdr.type=VGPU_CMD_TRANSFER_TO_HOST_2D;
     c.r.width=CUR_W;c.r.height=CUR_H;c.offset=0;c.resource_id=2;
     vgpu_hdr_t r={0};vgpu_send(&c,sizeof(c),&r,sizeof(r));}
    if(g_cursor_active){
        vgpu_cursor_cmd_t c={0};c.hdr.type=VGPU_CMD_UPDATE_CURSOR;
        c.pos.scanout_id=0;c.resource_id=2;cursor_send(&c,sizeof(c));}
}

int virtio_gpu_get_displays(vgpu_display_t *out,int max_count){
    (void)out;(void)max_count;return 0;
}

int virtio_gpu_set_scanout_ex(int sid,int rid,int x,int y,int w,int h){
    if(!g_active) return 0;
    vgpu_set_scanout_t c={0};c.hdr.type=VGPU_CMD_SET_SCANOUT;
    c.r.x=(uint32_t)x;c.r.y=(uint32_t)y;c.r.width=(uint32_t)w;c.r.height=(uint32_t)h;
    c.scanout_id=(uint32_t)sid;c.resource_id=(uint32_t)rid;
    vgpu_hdr_t r={0};
    if(!vgpu_send(&c,sizeof(c),&r,sizeof(r))) return 0;
    return(r.type==VGPU_RESP_OK_NODATA)?1:0;
}

void virtio_gpu_flush(int x,int y,int w,int h) {
    if(!g_active) return;
    __asm__ volatile("mfence":::"memory");
    {vgpu_transfer_t c={0};c.hdr.type=VGPU_CMD_TRANSFER_TO_HOST_2D;
     c.r.x=(uint32_t)x;c.r.y=(uint32_t)y;c.r.width=(uint32_t)w;c.r.height=(uint32_t)h;
     c.offset=(uint64_t)y*(uint64_t)g_width*4ULL+(uint64_t)x*4ULL;c.resource_id=1;
     vgpu_hdr_t r={0};vgpu_send(&c,sizeof(c),&r,sizeof(r));}
    {vgpu_flush_t c={0};c.hdr.type=VGPU_CMD_RESOURCE_FLUSH;
     c.r.x=(uint32_t)x;c.r.y=(uint32_t)y;c.r.width=(uint32_t)w;c.r.height=(uint32_t)h;
     c.resource_id=1;vgpu_hdr_t r={0};vgpu_send(&c,sizeof(c),&r,sizeof(r));}
}