/*
 * hal/virtio_gpu.c — VirtIO-GPU 2D driver  (legacy PCI transport)
 *
 * Implements the minimal VirtIO-GPU protocol needed to:
 *   • Create a 2D host resource backed by the GOP framebuffer in guest RAM.
 *   • Set that resource as the primary scanout (display output).
 *   • Flush changed pixel regions to the display each compositor frame.
 *
 * Transport: VirtIO 0.9.x legacy PCI (BAR0 = I/O port base).
 * Queue 0 (controlq) carries all 2D GPU commands; queue 1 (cursorq)
 * is left unused.
 *
 * All GPU commands are sent synchronously (polling the used ring).
 * No IRQ handler is registered — polling is fine for a kernel GUI loop.
 */

#include "virtio_gpu.h"
#include "fb.h"
#include "serial.h"
#include "../kernel/mm/pmm.h"
#include "../kernel/mm/vmm.h"
#include <stdint.h>
#include <stddef.h>

/* ── VirtIO legacy PCI I/O port offsets (from BAR0 base) ────────────────── */
#define VPCI_HOST_FEAT   0    /* r32  device feature bits */
#define VPCI_GUEST_FEAT  4    /* w32  driver feature bits */
#define VPCI_QUEUE_PFN   8    /* w32  queue physical page number (addr>>12) */
#define VPCI_QUEUE_SIZE  12   /* r16  max queue size in entries */
#define VPCI_QUEUE_SEL   14   /* w16  queue selector */
#define VPCI_QUEUE_NOTI  16   /* w16  queue notify (write to kick device) */
#define VPCI_STATUS      18   /* rw8  device status byte */
#define VPCI_ISR         19   /* r8   ISR status (clears on read) */

/* Device status bits */
#define VSTAT_RESET      0
#define VSTAT_ACK        1
#define VSTAT_DRIVER     2
#define VSTAT_DRIVER_OK  4

/* ── VirtIO descriptor / ring structures ─────────────────────────────────── */
#define VRING_DESC_F_NEXT  1
#define VRING_DESC_F_WRITE 2
#define QUEUE_SIZE         64   /* must match or be < device queue size */

typedef struct __attribute__((packed)) {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} virtq_desc_t;

typedef struct __attribute__((packed)) {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[QUEUE_SIZE];
} virtq_avail_t;

typedef struct __attribute__((packed)) {
    uint32_t id;
    uint32_t len;
} virtq_used_elem_t;

typedef struct __attribute__((packed)) {
    uint16_t flags;
    uint16_t idx;
    virtq_used_elem_t ring[QUEUE_SIZE];
} virtq_used_t;

/* ── VirtIO-GPU command types ────────────────────────────────────────────── */
#define VGPU_CMD_GET_DISPLAY_INFO        0x0100
#define VGPU_CMD_RESOURCE_CREATE_2D      0x0101
#define VGPU_CMD_SET_SCANOUT             0x0103
#define VGPU_CMD_RESOURCE_FLUSH          0x0104
#define VGPU_CMD_TRANSFER_TO_HOST_2D     0x0105
#define VGPU_CMD_RESOURCE_ATTACH_BACKING 0x0106
#define VGPU_CMD_UPDATE_CURSOR           0x0300
#define VGPU_CMD_MOVE_CURSOR             0x0301
#define VGPU_RESP_OK_NODATA              0x1100
#define VGPU_RESP_OK_DISPLAY_INFO        0x1101

/* VirtIO-GPU display format */
#define VGPU_FMT_B8G8R8X8_UNORM  2

/* ── VirtIO-GPU command/response structs ─────────────────────────────────── */

typedef struct __attribute__((packed)) {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint32_t padding;
} vgpu_hdr_t;   /* 24 bytes */

typedef struct __attribute__((packed)) {
    vgpu_hdr_t hdr;
    uint32_t   resource_id;
    uint32_t   format;
    uint32_t   width;
    uint32_t   height;
} vgpu_create2d_t;

typedef struct __attribute__((packed)) {
    vgpu_hdr_t hdr;
    uint32_t   resource_id;
    uint32_t   nr_entries;
} vgpu_attach_hdr_t;

typedef struct __attribute__((packed)) {
    uint64_t addr;
    uint32_t length;
    uint32_t padding;
} vgpu_mem_entry_t;

typedef struct __attribute__((packed)) {
    uint32_t x, y, width, height;
} vgpu_rect_t;

typedef struct __attribute__((packed)) {
    vgpu_hdr_t  hdr;
    vgpu_rect_t r;
    uint32_t    scanout_id;
    uint32_t    resource_id;
} vgpu_set_scanout_t;

typedef struct __attribute__((packed)) {
    vgpu_hdr_t  hdr;
    vgpu_rect_t r;
    uint64_t    offset;
    uint32_t    resource_id;
    uint32_t    padding;
} vgpu_transfer_t;

typedef struct __attribute__((packed)) {
    vgpu_hdr_t  hdr;
    vgpu_rect_t r;
    uint32_t    resource_id;
    uint32_t    padding;
} vgpu_flush_t;

/* ── Display info structures ─────────────────────────────────────────────── */

#define VGPU_MAX_SCANOUTS_INTERNAL 16

typedef struct __attribute__((packed)) {
    vgpu_rect_t r;
    uint32_t    enabled;
    uint32_t    flags;
} vgpu_display_one_t;

typedef struct __attribute__((packed)) {
    vgpu_hdr_t        hdr;
    vgpu_display_one_t pmodes[VGPU_MAX_SCANOUTS_INTERNAL];
} vgpu_resp_display_info_t;

/* ── Cursor command structure ────────────────────────────────────────────── */

typedef struct __attribute__((packed)) {
    vgpu_hdr_t hdr;
    struct { uint32_t scanout_id; int32_t x, y; } pos;
    uint32_t resource_id;
    uint32_t hot_x, hot_y;
    uint32_t padding;
} vgpu_cursor_cmd_t;

/* ── Driver state ─────────────────────────────────────────────────────────── */
static int       g_active    = 0;
static uint16_t  g_iobase    = 0;
static int       g_width     = 0;
static int       g_height    = 0;
static uint64_t  g_fb_phys   = 0;

/* Virtqueue pointers (2 physical pages: desc+avail in page 0, used in page 1) */
static virtq_desc_t  *g_desc  = NULL;
static virtq_avail_t *g_avail = NULL;
static virtq_used_t  *g_used  = NULL;
static uint16_t       g_avail_idx = 0;
static uint16_t       g_used_idx  = 0;

/* Command / response buffers (2 physical pages: cmd in page 0, resp in page 1) */
static uint8_t  *g_cmd_virt  = NULL;
static uint8_t  *g_resp_virt = NULL;
static uint64_t  g_cmd_phys  = 0;
static uint64_t  g_resp_phys = 0;

/* ── Cursorq (queue 1) state ─────────────────────────────────────────────── */
static int            g_cursor_active  = 0;
static virtq_desc_t  *g_cq_desc  = NULL;
static virtq_avail_t *g_cq_avail = NULL;
static virtq_used_t  *g_cq_used  = NULL;
static uint16_t       g_cq_avail_idx = 0;
static uint16_t       g_cq_used_idx  = 0;

/* Cursor resource pixel buffer (1 page = 4096 bytes, 64×64×4 = 16384 bytes → 4 pages) */
static uint8_t  *g_cur_pix_virt = NULL;
static uint64_t  g_cur_pix_phys = 0;

/* Cursor command / response buffers (1 page each) */
static uint8_t  *g_cur_cmd_virt  = NULL;
static uint8_t  *g_cur_resp_virt = NULL;
static uint64_t  g_cur_cmd_phys  = 0;
static uint64_t  g_cur_resp_phys = 0;

/* ── Port I/O helpers ─────────────────────────────────────────────────────── */
static inline void     _outb(uint16_t p, uint8_t  v){ __asm__ volatile("outb %0,%1"::"a"(v),"Nd"(p)); }
static inline void     _outw(uint16_t p, uint16_t v){ __asm__ volatile("outw %0,%1"::"a"(v),"Nd"(p)); }
static inline void     _outl(uint16_t p, uint32_t v){ __asm__ volatile("outl %0,%1"::"a"(v),"Nd"(p)); }
static inline uint16_t _inw (uint16_t p){ uint16_t v; __asm__ volatile("inw %1,%0":"=a"(v):"Nd"(p)); return v; }
static inline uint32_t _inl (uint16_t p){ uint32_t v; __asm__ volatile("inl %1,%0":"=a"(v):"Nd"(p)); return v; }

#define MFB __asm__ volatile("mfence":::"memory")

/* ── PCI config space ────────────────────────────────────────────────────── */
#define PCI_CFG_ADDR 0xCF8
#define PCI_CFG_DATA 0xCFC

static uint32_t pci_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off)
{
    _outl(PCI_CFG_ADDR, 0x80000000u | ((uint32_t)bus << 16) |
                        ((uint32_t)dev << 11) | ((uint32_t)fn << 8) | (off & 0xFC));
    return _inl(PCI_CFG_DATA);
}

static void pci_write32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint32_t v)
{
    _outl(PCI_CFG_ADDR, 0x80000000u | ((uint32_t)bus << 16) |
                        ((uint32_t)dev << 11) | ((uint32_t)fn << 8) | (off & 0xFC));
    _outl(PCI_CFG_DATA, v);
}

/* ── Find VirtIO-GPU PCI device, return I/O base or 0 ───────────────────── */
static uint16_t find_virtio_gpu(void)
{
    for (uint32_t bus = 0; bus < 8; bus++) {
        for (uint32_t dev = 0; dev < 32; dev++) {
            uint32_t id = pci_read32((uint8_t)bus, (uint8_t)dev, 0, 0);
            if ((id & 0xFFFF)       != 0x1AF4) continue;  /* vendor */
            if (((id >> 16) & 0xFFFF) != 0x1050) continue;  /* device */

            /* BAR0 — must be I/O space (bit 0 = 1) for legacy transport */
            uint32_t bar0 = pci_read32((uint8_t)bus, (uint8_t)dev, 0, 0x10);
            if (!(bar0 & 1)) {
                serial_puts("[VGPU] BAR0 is MMIO — not legacy transport. Skipping.\n");
                continue;
            }

            /* Enable I/O access + bus-mastering in command register */
            uint32_t cmd = pci_read32((uint8_t)bus, (uint8_t)dev, 0, 4);
            pci_write32((uint8_t)bus, (uint8_t)dev, 0, 4, cmd | 0x5);

            return (uint16_t)(bar0 & ~0x3U);
        }
    }
    return 0;
}

/* ── Virtqueue: allocate and register with device ────────────────────────── */
static int setup_controlq(void)
{
    _outw(g_iobase + VPCI_QUEUE_SEL, 0);           /* select queue 0 */
    uint16_t qsz = _inw(g_iobase + VPCI_QUEUE_SIZE);
    if (qsz == 0) { serial_puts("[VGPU] Queue 0 unavailable.\n"); return 0; }
    if (qsz > QUEUE_SIZE) qsz = QUEUE_SIZE;

    /*
     * Legacy virtqueue layout in a single contiguous allocation (2 pages):
     *   Page 0: descriptor table (QSIZE*16 bytes) + available ring (6+QSIZE*2)
     *   Page 1: used ring (6 + QSIZE*8 bytes)
     *
     * The used ring must begin on a page boundary.
     */
    void *q_phys = pmm_alloc_contiguous(2);
    if (!q_phys) { serial_puts("[VGPU] OOM for virtqueue.\n"); return 0; }

    uint8_t *q = (uint8_t *)phys_to_virt((uint64_t)q_phys);
    for (int i = 0; i < 2 * 4096; i++) q[i] = 0;   /* zero the queue */

    g_desc  = (virtq_desc_t  *)(q);
    g_avail = (virtq_avail_t *)(q + (uint64_t)qsz * 16);
    g_used  = (virtq_used_t  *)(q + 4096);           /* page 1 */

    /* Hand the physical page number to the device */
    _outl(g_iobase + VPCI_QUEUE_PFN, (uint32_t)((uint64_t)q_phys / 4096));
    return 1;
}

/* ── Low-level: dispatch one command (cmd_phys → resp_phys) ─────────────── */
static int vgpu_submit(uint64_t cmd_phys, uint32_t cmd_len,
                       uint64_t resp_phys, uint32_t resp_len)
{
    /* Descriptor 0: command (device reads) */
    g_desc[0].addr  = cmd_phys;
    g_desc[0].len   = cmd_len;
    g_desc[0].flags = VRING_DESC_F_NEXT;
    g_desc[0].next  = 1;

    /* Descriptor 1: response (device writes) */
    g_desc[1].addr  = resp_phys;
    g_desc[1].len   = resp_len;
    g_desc[1].flags = VRING_DESC_F_WRITE;
    g_desc[1].next  = 0;

    /* Put descriptor 0 in the available ring */
    uint16_t slot = g_avail_idx % QUEUE_SIZE;
    g_avail->ring[slot] = 0;
    MFB;
    g_avail->idx = ++g_avail_idx;
    MFB;

    /* Kick the device (queue 0) */
    _outw(g_iobase + VPCI_QUEUE_NOTI, 0);

    /* Poll used ring until the device completes the command */
    uint32_t timeout = 20000000;
    while (g_used->idx == g_used_idx && --timeout) __asm__ volatile("pause");
    if (!timeout) { serial_puts("[VGPU] Command timed out.\n"); return 0; }

    g_used_idx = g_used->idx;
    return 1;
}

/*
 * vgpu_send — copy a small struct into g_cmd_virt, submit, read response.
 * For the attach-backing command (already built in g_cmd_virt) call
 * vgpu_submit(g_cmd_phys, len, g_resp_phys, sizeof(vgpu_hdr_t)) directly.
 */
static int vgpu_send(const void *cmd, uint32_t cmd_len,
                     void *resp, uint32_t resp_len)
{
    const uint8_t *s = (const uint8_t *)cmd;
    for (uint32_t i = 0; i < cmd_len; i++) g_cmd_virt[i] = s[i];

    if (!vgpu_submit(g_cmd_phys, cmd_len, g_resp_phys, resp_len)) return 0;

    if (resp) {
        uint8_t *d = (uint8_t *)resp;
        for (uint32_t i = 0; i < resp_len; i++) d[i] = g_resp_virt[i];
    }
    return 1;
}

/* ── Simple hex print for serial (no printf) ─────────────────────────────── */
static void print_hex16(uint16_t v)
{
    char buf[5];
    for (int i = 3; i >= 0; i--) { int n = v & 0xF; buf[i] = n < 10 ? '0'+n : 'a'+n-10; v >>= 4; }
    buf[4] = 0;
    serial_puts(buf);
}

/* ── Public: init ────────────────────────────────────────────────────────── */
int virtio_gpu_init(void)
{
    g_width  = (int)fb_get_width();
    g_height = (int)fb_get_height();

    /* The Limine GOP framebuffer is guest RAM when booted with UEFI +
     * -device virtio-gpu-pci.  virt_to_phys() converts the HHDM pointer. */
    g_fb_phys = virt_to_phys(fb_get_base());

    /* 1. Locate device */
    g_iobase = find_virtio_gpu();
    if (!g_iobase) {
        serial_puts("[VGPU] VirtIO-GPU PCI device not found.\n");
        return 0;
    }
    serial_puts("[VGPU] Found at I/O base 0x"); print_hex16(g_iobase); serial_puts("\n");

    /* 2. Reset → acknowledge → driver */
    _outb(g_iobase + VPCI_STATUS, VSTAT_RESET);
    _outb(g_iobase + VPCI_STATUS, (uint8_t)(VSTAT_ACK | VSTAT_DRIVER));

    /* 3. Feature negotiation — accept nothing (no EDID, no virgl) */
    _outl(g_iobase + VPCI_GUEST_FEAT, 0);

    /* 4. Set up virtqueue 0 (controlq) */
    if (!setup_controlq()) return 0;

    /* 5. Driver OK */
    _outb(g_iobase + VPCI_STATUS,
          (uint8_t)(VSTAT_ACK | VSTAT_DRIVER | VSTAT_DRIVER_OK));

    /* 6. Allocate command / response buffers (2 physical pages) */
    void *buf_phys = pmm_alloc_contiguous(2);
    if (!buf_phys) { serial_puts("[VGPU] OOM for cmd buffers.\n"); return 0; }
    g_cmd_phys  = (uint64_t)buf_phys;
    g_resp_phys = g_cmd_phys + 4096;
    g_cmd_virt  = (uint8_t *)phys_to_virt(g_cmd_phys);
    g_resp_virt = (uint8_t *)phys_to_virt(g_resp_phys);
    for (int i = 0; i < 2 * 4096; i++) g_cmd_virt[i] = 0;

    vgpu_hdr_t resp = {0};

    /* 7. RESOURCE_CREATE_2D */
    {
        vgpu_create2d_t cmd = {0};
        cmd.hdr.type    = VGPU_CMD_RESOURCE_CREATE_2D;
        cmd.resource_id = 1;
        cmd.format      = VGPU_FMT_B8G8R8X8_UNORM;
        cmd.width       = (uint32_t)g_width;
        cmd.height      = (uint32_t)g_height;
        if (!vgpu_send(&cmd, sizeof(cmd), &resp, sizeof(resp))) return 0;
        if (resp.type != VGPU_RESP_OK_NODATA) {
            serial_puts("[VGPU] RESOURCE_CREATE_2D rejected.\n"); return 0;
        }
    }

    /* 8. RESOURCE_ATTACH_BACKING
     *    The command header + one mem-entry is 40 bytes total — fits in
     *    g_cmd_virt.  We build it there directly and call vgpu_submit(). */
    {
        vgpu_attach_hdr_t *ah = (vgpu_attach_hdr_t *)g_cmd_virt;
        ah->hdr.type    = VGPU_CMD_RESOURCE_ATTACH_BACKING;
        ah->hdr.flags   = 0; ah->hdr.fence_id = 0;
        ah->hdr.ctx_id  = 0; ah->hdr.padding  = 0;
        ah->resource_id = 1;
        ah->nr_entries  = 1;

        vgpu_mem_entry_t *me = (vgpu_mem_entry_t *)(g_cmd_virt + sizeof(vgpu_attach_hdr_t));
        uint64_t fb_bytes = (uint64_t)g_width * (uint64_t)g_height * 4ULL;
        me->addr    = g_fb_phys;
        me->length  = (uint32_t)fb_bytes;
        me->padding = 0;

        uint32_t total = (uint32_t)(sizeof(vgpu_attach_hdr_t) + sizeof(vgpu_mem_entry_t));
        if (!vgpu_submit(g_cmd_phys, total, g_resp_phys, (uint32_t)sizeof(vgpu_hdr_t)))
            return 0;

        vgpu_hdr_t *r = (vgpu_hdr_t *)g_resp_virt;
        if (r->type != VGPU_RESP_OK_NODATA) {
            serial_puts("[VGPU] RESOURCE_ATTACH_BACKING rejected.\n"); return 0;
        }
    }

    /* 9. SET_SCANOUT — connect resource 1 to display output 0 */
    {
        vgpu_set_scanout_t cmd = {0};
        cmd.hdr.type    = VGPU_CMD_SET_SCANOUT;
        cmd.r.x = 0; cmd.r.y = 0;
        cmd.r.width  = (uint32_t)g_width;
        cmd.r.height = (uint32_t)g_height;
        cmd.scanout_id  = 0;
        cmd.resource_id = 1;
        if (!vgpu_send(&cmd, sizeof(cmd), &resp, sizeof(resp))) return 0;
        if (resp.type != VGPU_RESP_OK_NODATA) {
            serial_puts("[VGPU] SET_SCANOUT rejected.\n"); return 0;
        }
    }

    g_active = 1;
    serial_puts("[VGPU] VirtIO-GPU ready. Scanout 0 active.\n");
    return 1;
}

int virtio_gpu_active(void) { return g_active; }

/* ── Cursorq (queue 1) helpers ───────────────────────────────────────────── */

static int setup_cursorq(void)
{
    _outw(g_iobase + VPCI_QUEUE_SEL, 1);           /* select queue 1 */
    uint16_t qsz = _inw(g_iobase + VPCI_QUEUE_SIZE);
    if (qsz == 0) { serial_puts("[VGPU] Cursorq unavailable.\n"); return 0; }
    if (qsz > QUEUE_SIZE) qsz = QUEUE_SIZE;

    void *q_phys = pmm_alloc_contiguous(2);
    if (!q_phys) { serial_puts("[VGPU] OOM for cursorq.\n"); return 0; }

    uint8_t *q = (uint8_t *)phys_to_virt((uint64_t)q_phys);
    for (int i = 0; i < 2 * 4096; i++) q[i] = 0;

    g_cq_desc  = (virtq_desc_t  *)(q);
    g_cq_avail = (virtq_avail_t *)(q + (uint64_t)qsz * 16);
    g_cq_used  = (virtq_used_t  *)(q + 4096);

    _outl(g_iobase + VPCI_QUEUE_PFN, (uint32_t)((uint64_t)q_phys / 4096));
    return 1;
}

/* Submit one command via cursorq (polling) */
static int cursorq_submit(uint64_t cmd_phys, uint32_t cmd_len,
                           uint64_t resp_phys, uint32_t resp_len)
{
    g_cq_desc[0].addr  = cmd_phys;
    g_cq_desc[0].len   = cmd_len;
    g_cq_desc[0].flags = VRING_DESC_F_NEXT;
    g_cq_desc[0].next  = 1;

    g_cq_desc[1].addr  = resp_phys;
    g_cq_desc[1].len   = resp_len;
    g_cq_desc[1].flags = VRING_DESC_F_WRITE;
    g_cq_desc[1].next  = 0;

    uint16_t slot = g_cq_avail_idx % QUEUE_SIZE;
    g_cq_avail->ring[slot] = 0;
    MFB;
    g_cq_avail->idx = ++g_cq_avail_idx;
    MFB;

    _outw(g_iobase + VPCI_QUEUE_NOTI, 1);   /* kick queue 1 */

    uint32_t timeout = 20000000;
    while (g_cq_used->idx == g_cq_used_idx && --timeout) __asm__ volatile("pause");
    if (!timeout) { serial_puts("[VGPU] Cursor command timed out.\n"); return 0; }

    g_cq_used_idx = g_cq_used->idx;
    return 1;
}

static int cursor_send(const void *cmd, uint32_t cmd_len)
{
    const uint8_t *s = (const uint8_t *)cmd;
    for (uint32_t i = 0; i < cmd_len; i++) g_cur_cmd_virt[i] = s[i];
    return cursorq_submit(g_cur_cmd_phys, cmd_len,
                          g_cur_resp_phys, (uint32_t)sizeof(vgpu_hdr_t));
}

/* ── Default cursor image: 12×19 arrow on transparent background ─────────── */

#define CUR_IMG_W 64
#define CUR_IMG_H 64

/* cursor_bmp is the software cursor shape defined in gfx.c — we replicate
 * the same 12×19 arrow here for the GPU cursor default image. */
static const uint8_t s_arrow_bmp[19][12] = {
    {1,0,0,0,0,0,0,0,0,0,0,0},
    {1,1,0,0,0,0,0,0,0,0,0,0},
    {1,2,1,0,0,0,0,0,0,0,0,0},
    {1,2,2,1,0,0,0,0,0,0,0,0},
    {1,2,2,2,1,0,0,0,0,0,0,0},
    {1,2,2,2,2,1,0,0,0,0,0,0},
    {1,2,2,2,2,2,1,0,0,0,0,0},
    {1,2,2,2,2,2,2,1,0,0,0,0},
    {1,2,2,2,2,2,2,2,1,0,0,0},
    {1,2,2,2,2,2,1,1,1,0,0,0},
    {1,2,2,1,2,2,1,0,0,0,0,0},
    {1,2,1,0,1,2,2,1,0,0,0,0},
    {1,1,0,0,1,2,2,1,0,0,0,0},
    {0,0,0,0,0,1,2,2,1,0,0,0},
    {0,0,0,0,0,1,2,2,1,0,0,0},
    {0,0,0,0,0,0,1,2,2,1,0,0},
    {0,0,0,0,0,0,1,2,2,1,0,0},
    {0,0,0,0,0,0,0,1,1,0,0,0},
    {0,0,0,0,0,0,0,0,0,0,0,0},
};

static void fill_default_cursor_image(uint32_t *pixels)
{
    /* Zero all pixels (fully transparent) */
    for (int i = 0; i < CUR_IMG_W * CUR_IMG_H; i++) pixels[i] = 0x00000000u;

    /* Draw the arrow (1=white outline, 2=dark fill) */
    for (int r = 0; r < 19; r++) {
        for (int c = 0; c < 12; c++) {
            if (s_arrow_bmp[r][c] == 1)
                pixels[r * CUR_IMG_W + c] = 0xFFFFFFFFu;  /* BGRA white, full alpha */
            else if (s_arrow_bmp[r][c] == 2)
                pixels[r * CUR_IMG_W + c] = 0xFF222222u;  /* BGRA dark, full alpha */
        }
    }
}

/* ── Public: cursor init ─────────────────────────────────────────────────── */

int virtio_gpu_cursor_init(void)
{
    if (!g_active) return 0;

    /* 1. Set up cursorq (queue 1) */
    if (!setup_cursorq()) return 0;

    /* 2. Allocate cursor pixel buffer (64×64×4 = 16384 bytes → 4 pages) */
    void *pix_phys = pmm_alloc_contiguous(4);
    if (!pix_phys) { serial_puts("[VGPU] OOM for cursor pixels.\n"); return 0; }
    g_cur_pix_phys = (uint64_t)pix_phys;
    g_cur_pix_virt = (uint8_t *)phys_to_virt(g_cur_pix_phys);
    for (int i = 0; i < 4 * 4096; i++) g_cur_pix_virt[i] = 0;

    /* 3. Allocate cursor cmd/resp buffers (1 page each) */
    void *cbuf_phys = pmm_alloc_contiguous(2);
    if (!cbuf_phys) { serial_puts("[VGPU] OOM for cursor bufs.\n"); return 0; }
    g_cur_cmd_phys  = (uint64_t)cbuf_phys;
    g_cur_resp_phys = g_cur_cmd_phys + 4096;
    g_cur_cmd_virt  = (uint8_t *)phys_to_virt(g_cur_cmd_phys);
    g_cur_resp_virt = (uint8_t *)phys_to_virt(g_cur_resp_phys);
    for (int i = 0; i < 2 * 4096; i++) g_cur_cmd_virt[i] = 0;

    /* 4. RESOURCE_CREATE_2D for cursor (resource_id=2, 64×64) */
    {
        vgpu_create2d_t cmd = {0};
        cmd.hdr.type    = VGPU_CMD_RESOURCE_CREATE_2D;
        cmd.resource_id = 2;
        cmd.format      = VGPU_FMT_B8G8R8X8_UNORM;
        cmd.width       = CUR_IMG_W;
        cmd.height      = CUR_IMG_H;
        vgpu_hdr_t resp = {0};
        if (!vgpu_send(&cmd, sizeof(cmd), &resp, sizeof(resp))) return 0;
        if (resp.type != VGPU_RESP_OK_NODATA) {
            serial_puts("[VGPU] Cursor RESOURCE_CREATE_2D rejected.\n"); return 0;
        }
    }

    /* 5. RESOURCE_ATTACH_BACKING for cursor resource */
    {
        vgpu_attach_hdr_t *ah = (vgpu_attach_hdr_t *)g_cmd_virt;
        ah->hdr.type    = VGPU_CMD_RESOURCE_ATTACH_BACKING;
        ah->hdr.flags   = 0; ah->hdr.fence_id = 0;
        ah->hdr.ctx_id  = 0; ah->hdr.padding  = 0;
        ah->resource_id = 2;
        ah->nr_entries  = 1;

        vgpu_mem_entry_t *me = (vgpu_mem_entry_t *)(g_cmd_virt + sizeof(vgpu_attach_hdr_t));
        me->addr    = g_cur_pix_phys;
        me->length  = CUR_IMG_W * CUR_IMG_H * 4;
        me->padding = 0;

        uint32_t total = (uint32_t)(sizeof(vgpu_attach_hdr_t) + sizeof(vgpu_mem_entry_t));
        if (!vgpu_submit(g_cmd_phys, total, g_resp_phys, (uint32_t)sizeof(vgpu_hdr_t)))
            return 0;

        vgpu_hdr_t *r = (vgpu_hdr_t *)g_resp_virt;
        if (r->type != VGPU_RESP_OK_NODATA) {
            serial_puts("[VGPU] Cursor ATTACH_BACKING rejected.\n"); return 0;
        }
    }

    /* 6. Fill default cursor image and upload it */
    fill_default_cursor_image((uint32_t *)g_cur_pix_virt);
    virtio_gpu_cursor_set_image((const uint32_t *)g_cur_pix_virt);

    g_cursor_active = 1;
    serial_puts("[VGPU] Hardware cursor initialized.\n");
    return 1;
}

/* ── Public: cursor move ─────────────────────────────────────────────────── */

void virtio_gpu_cursor_move(int x, int y)
{
    if (!g_cursor_active || !g_active) return;

    vgpu_cursor_cmd_t cmd = {0};
    cmd.hdr.type        = VGPU_CMD_MOVE_CURSOR;
    cmd.pos.scanout_id  = 0;
    cmd.pos.x           = x;
    cmd.pos.y           = y;
    cmd.resource_id     = 2;
    cmd.hot_x           = 0;
    cmd.hot_y           = 0;
    cursor_send(&cmd, sizeof(cmd));
}

/* ── Public: cursor set image ────────────────────────────────────────────── */

void virtio_gpu_cursor_set_image(const uint32_t *pixels)
{
    if (!g_active) return;
    if (!g_cur_pix_virt || !pixels) return;

    /* Copy pixel data to cursor backing store */
    const uint8_t *src = (const uint8_t *)pixels;
    uint32_t nbytes = CUR_IMG_W * CUR_IMG_H * 4;
    for (uint32_t i = 0; i < nbytes; i++) g_cur_pix_virt[i] = src[i];

    /* TRANSFER_TO_HOST_2D for cursor resource (resource_id=2) via controlq */
    {
        vgpu_transfer_t cmd = {0};
        cmd.hdr.type    = VGPU_CMD_TRANSFER_TO_HOST_2D;
        cmd.r.x = 0; cmd.r.y = 0;
        cmd.r.width  = CUR_IMG_W;
        cmd.r.height = CUR_IMG_H;
        cmd.offset      = 0;
        cmd.resource_id = 2;
        vgpu_hdr_t resp = {0};
        vgpu_send(&cmd, sizeof(cmd), &resp, sizeof(resp));
    }

    /* UPDATE_CURSOR via cursorq */
    if (g_cursor_active) {
        vgpu_cursor_cmd_t cmd = {0};
        cmd.hdr.type        = VGPU_CMD_UPDATE_CURSOR;
        cmd.pos.scanout_id  = 0;
        cmd.pos.x           = 0;
        cmd.pos.y           = 0;
        cmd.resource_id     = 2;
        cmd.hot_x           = 0;
        cmd.hot_y           = 0;
        cursor_send(&cmd, sizeof(cmd));
    }
}

/* ── Public: display info ────────────────────────────────────────────────── */

int virtio_gpu_get_displays(vgpu_display_t *out, int max_count)
{
    if (!g_active || !out || max_count <= 0) return 0;

    /* Send GET_DISPLAY_INFO — command is just a header */
    vgpu_hdr_t cmd = {0};
    cmd.type = VGPU_CMD_GET_DISPLAY_INFO;

    /* Response: header + up to 16 display modes */
    vgpu_resp_display_info_t resp;
    for (int i = 0; i < (int)sizeof(resp); i++) ((uint8_t *)&resp)[i] = 0;

    if (!vgpu_send(&cmd, sizeof(cmd), &resp, sizeof(resp))) return 0;

    if (resp.hdr.type != VGPU_RESP_OK_DISPLAY_INFO &&
        resp.hdr.type != VGPU_RESP_OK_NODATA) return 0;

    int count = 0;
    int limit = max_count < VGPU_MAX_SCANOUTS_INTERNAL ? max_count : VGPU_MAX_SCANOUTS_INTERNAL;
    for (int i = 0; i < limit; i++) {
        if (!resp.pmodes[i].enabled) continue;
        out[count].enabled = 1;
        out[count].x       = (int)resp.pmodes[i].r.x;
        out[count].y       = (int)resp.pmodes[i].r.y;
        out[count].w       = (int)resp.pmodes[i].r.width;
        out[count].h       = (int)resp.pmodes[i].r.height;
        count++;
    }
    return count;
}

int virtio_gpu_set_scanout_ex(int scanout_id, int resource_id,
                               int x, int y, int w, int h)
{
    if (!g_active) return 0;

    vgpu_set_scanout_t cmd = {0};
    cmd.hdr.type    = VGPU_CMD_SET_SCANOUT;
    cmd.r.x         = (uint32_t)x;
    cmd.r.y         = (uint32_t)y;
    cmd.r.width     = (uint32_t)w;
    cmd.r.height    = (uint32_t)h;
    cmd.scanout_id  = (uint32_t)scanout_id;
    cmd.resource_id = (uint32_t)resource_id;

    vgpu_hdr_t resp = {0};
    if (!vgpu_send(&cmd, sizeof(cmd), &resp, sizeof(resp))) return 0;
    return (resp.type == VGPU_RESP_OK_NODATA) ? 1 : 0;
}

/* ── Public: flush ───────────────────────────────────────────────────────── */
void virtio_gpu_flush(int x, int y, int w, int h)
{
    if (!g_active) return;

    /* TRANSFER_TO_HOST_2D — tell GPU to read from guest RAM */
    {
        vgpu_transfer_t cmd = {0};
        cmd.hdr.type    = VGPU_CMD_TRANSFER_TO_HOST_2D;
        cmd.r.x = (uint32_t)x; cmd.r.y = (uint32_t)y;
        cmd.r.width = (uint32_t)w; cmd.r.height = (uint32_t)h;
        cmd.offset      = (uint64_t)y * (uint64_t)g_width * 4ULL +
                          (uint64_t)x * 4ULL;
        cmd.resource_id = 1;
        vgpu_hdr_t resp = {0};
        vgpu_send(&cmd, sizeof(cmd), &resp, sizeof(resp));
    }

    /* RESOURCE_FLUSH — push to the actual display */
    {
        vgpu_flush_t cmd = {0};
        cmd.hdr.type    = VGPU_CMD_RESOURCE_FLUSH;
        cmd.r.x = (uint32_t)x; cmd.r.y = (uint32_t)y;
        cmd.r.width = (uint32_t)w; cmd.r.height = (uint32_t)h;
        cmd.resource_id = 1;
        vgpu_hdr_t resp = {0};
        vgpu_send(&cmd, sizeof(cmd), &resp, sizeof(resp));
    }
}
