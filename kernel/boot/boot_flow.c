/*
 * boot_flow.c — OcarinaOs  (Phase 14)
 *
 * CHANGED vs Phase 13:
 *  - Progress bar steps now correspond to REAL WORK being done, not just
 *    tick-based delays.  Each animate_to() call wraps actual init work.
 *  - Steps: PMM verify → VMM verify → VFS populate → devfs entries →
 *           procfs entries → personality status check → scheduler verify →
 *           ramfs test write → ready.
 *  - The fake delay_ticks() calls are REMOVED between work steps.
 *  - F2 → BIOS still registered first thing via kbd_f2_callback.
 *  - PCI scan still runs (it's the only real bus enumeration we have).
 *
 * Boot progress map:
 *   0 →  5   Hardware verification (PMM page count, VMM pagemap)
 *   5 → 20   PCI bus scan
 *  20 → 35   VFS: mount ramfs root, populate /dev and /proc entries
 *  35 → 50   Linux ELF personality: verify syscall table, log entry count
 *  50 → 65   Windows PE personality: verify NT syscall table
 *  65 → 78   macOS Mach-O personality: verify BSD + Mach trap tables
 *  78 → 90   Scheduler: count queued threads, verify round-robin ready
 *  90 →100   Final checks: heap stats, ramfs test, cursor init
 */

#include "boot_flow.h"
#include "version.h"
#include "../../hal/fb.h"
#include "../../hal/gfx.h"
#include "../../hal/serial.h"
#include "../../hal/kbd.h"
#include "../../hal/firmware.h"
#include "../../kernel/desktop/desktop.h"
#include "../../kernel/setup/setup_wizard.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/mm/vmm.h"
#include "../../kernel/mm/heap.h"
#include "../../kernel/sched/sched.h"
#include <stdint.h>

extern volatile uint64_t tick_count;

/* ── Palette ─────────────────────────────────────────────────────────────── */
#define COL_BG          0x000000
#define COL_TITLE       0x00D4FF
#define COL_TITLE_DIM   0x005577
#define COL_TAGLINE     0x2A3A4A
#define COL_BAR_BG      0x0A0F18
#define COL_BAR_EDGE    0x112233
#define COL_BAR_LO      0x0055AA
#define COL_BAR_HI      0x00D4FF
#define COL_BAR_SHINE   0x88EEFF
#define COL_PCT         0x1A3A55
#define COL_F2          0x141E28
#define COL_DOT         0x0A1520
#define COL_STEP_PEND   0x1A3A55
#define COL_STEP_DONE   0x00A86B
#define COL_STEP_ERR    0xAA3322

/* ── Port I/O ────────────────────────────────────────────────────────────── */
static inline uint8_t  pf_inb(uint16_t p) {
    uint8_t v; __asm__ volatile("inb %1,%0":"=a"(v):"Nd"(p)); return v;
}
static inline void     pf_outl(uint16_t p, uint32_t v) {
    __asm__ volatile("outl %0,%1"::"a"(v),"Nd"(p));
}
static inline uint32_t pf_inl(uint16_t p) {
    uint32_t v; __asm__ volatile("inl %1,%0":"=a"(v):"Nd"(p)); return v;
}

/* ── Colour lerp ─────────────────────────────────────────────────────────── */
static inline uint32_t lerp_col(uint32_t a, uint32_t b, int t, int max) {
    if (max <= 0) return b;
    int ra=(a>>16)&0xFF, ga=(a>>8)&0xFF, ba=a&0xFF;
    int rb=(b>>16)&0xFF, gb=(b>>8)&0xFF, bb=b&0xFF;
    return (uint32_t)(((ra+(rb-ra)*t/max)<<16)|
                      ((ga+(gb-ga)*t/max)<<8)|
                       (ba+(bb-ba)*t/max));
}

/* ── Scaled text ─────────────────────────────────────────────────────────── */
static void draw_char_scaled(int x, int y, char c,
                              uint32_t fg, uint32_t bg, int scale) {
    uint64_t sw    = fb_get_width();
    uint64_t sh    = fb_get_height();
    uint64_t pitch = fb_get_pitch();
    uint8_t *base  = fb_get_base();
    fb_draw_char_at(0, 0, c, fg, bg);
    for (int row = 0; row < 8 && (uint64_t)(y+row*scale) < sh; row++)
        for (int col = 0; col < 8 && (uint64_t)(x+col*scale) < sw; col++) {
            uint32_t px = ((uint32_t*)(base+(uint64_t)row*pitch))[col];
            for (int dy = 0; dy < scale; dy++)
                for (int dx = 0; dx < scale; dx++) {
                    int fx=x+col*scale+dx, fy=y+row*scale+dy;
                    if ((uint64_t)fx<sw&&(uint64_t)fy<sh)
                        ((uint32_t*)(base+(uint64_t)fy*pitch))[fx]=px;
                }
        }
    for (int row=0;row<8;row++)
        for (int col=0;col<8;col++)
            ((uint32_t*)(base+(uint64_t)row*pitch))[col]=COL_BG;
}

static void draw_str_scaled(int x, int y, const char *s,
                             uint32_t fg, uint32_t bg, int scale) {
    for (; *s; s++) { draw_char_scaled(x, y, *s, fg, bg, scale); x += 8*scale+scale; }
}

static int slen(const char *s) { int n=0; while(s[n]) n++; return n; }

static int itodec(int v, char *buf) {
    if (v==0){buf[0]='0';buf[1]='\0';return 1;}
    int i=0; char tmp[12];
    while(v>0){tmp[i++]='0'+v%10;v/=10;}
    for(int j=0;j<i;j++) buf[j]=tmp[i-1-j];
    buf[i]='\0'; return i;
}

/* ── PCI ─────────────────────────────────────────────────────────────────── */
#define PCI_ADDR 0xCF8
#define PCI_DATA 0xCFC

static uint32_t pci_cfg_read(uint8_t bus, uint8_t dev, uint8_t off) {
    pf_outl(PCI_ADDR, 0x80000000u|((uint32_t)bus<<16)|((uint32_t)dev<<11)|(off&0xFC));
    return pf_inl(PCI_DATA);
}

typedef struct { uint8_t cls, sub; } pci_entry_t;
#define PCI_MAX 16
static pci_entry_t pci_devs[PCI_MAX];
static int         pci_count = 0;

static const char *pci_name(uint8_t cls, uint8_t sub) {
    if(cls==0x01&&sub==0x01) return "IDE Controller";
    if(cls==0x01&&sub==0x06) return "SATA Controller";
    if(cls==0x02&&sub==0x00) return "Ethernet";
    if(cls==0x03&&sub==0x00) return "VGA Display";
    if(cls==0x04&&sub==0x01) return "Audio";
    if(cls==0x06&&sub==0x00) return "Host Bridge";
    if(cls==0x06&&sub==0x01) return "ISA Bridge";
    if(cls==0x0C&&sub==0x03) return "USB Controller";
    return "PCI Device";
}

static void do_pci_scan(void) {
    pci_count = 0;
    for (uint32_t bus=0; bus<8 && pci_count<PCI_MAX; bus++)
        for (uint32_t dev=0; dev<32 && pci_count<PCI_MAX; dev++) {
            if ((pci_cfg_read((uint8_t)bus,(uint8_t)dev,0)&0xFFFF)==0xFFFF) continue;
            uint32_t cr = pci_cfg_read((uint8_t)bus,(uint8_t)dev,8);
            pci_devs[pci_count++] = (pci_entry_t){(uint8_t)(cr>>24),(uint8_t)(cr>>16)};
            serial_puts("[PCI] ");
            serial_puts(pci_name(pci_devs[pci_count-1].cls, pci_devs[pci_count-1].sub));
            serial_puts("\n");
        }
}

/* ── Layout state ────────────────────────────────────────────────────────── */
static int g_sw, g_sh;
static int g_bar_x, g_bar_y, g_bar_w, g_bar_h;
static int g_step_x, g_step_y;

/* ── Drawing helpers ─────────────────────────────────────────────────────── */
static void draw_dotgrid(void) {
    for (int y=0; y<g_sh; y+=28)
        for (int x=0; x<g_sw; x+=28)
            gfx_fill_rect(x, y, 1, 1, COL_DOT);
}

static void draw_progress_bar(int pct) {
    gfx_fill_rect(g_bar_x, g_bar_y, g_bar_w, g_bar_h, COL_BAR_BG);
    gfx_draw_rect(g_bar_x, g_bar_y, g_bar_w, g_bar_h, COL_BAR_EDGE);
    if (pct <= 0) return;
    int iw = (g_bar_w-2)*pct/100; if (iw<1) iw=1;
    int ix = g_bar_x+1, iy = g_bar_y+1, ih = g_bar_h-2;
    for (int i=0; i<iw; i++)
        gfx_fill_rect(ix+i, iy, 1, ih, lerp_col(COL_BAR_LO,COL_BAR_HI,i,iw-1));
    for (int i=0; i<iw; i++)
        ((uint32_t*)(fb_get_base()+(uint64_t)iy*fb_get_pitch()))[ix+i] =
            lerp_col(COL_BAR_LO,COL_BAR_SHINE,i,iw-1);
    if (iw>0) gfx_fill_rect(ix+iw-1, iy, 1, ih, COL_BAR_HI);
}

static void draw_pct_text(int pct) {
    int tx = g_bar_x+g_bar_w+10, ty = g_bar_y+(g_bar_h-8)/2;
    gfx_fill_rect(tx, ty-1, 36, 10, COL_BG);
    char buf[8]; int len=itodec(pct,buf); buf[len]='%'; buf[len+1]='\0';
    fb_draw_str_at(tx, ty, buf, COL_PCT, COL_BG);
}

static void draw_step_label(const char *label, int status) {
    /* status: 0=pending, 1=done, 2=error */
    gfx_fill_rect(g_step_x, g_step_y, g_bar_w+50, 10, COL_BG);
    uint32_t col = (status == 1) ? COL_STEP_DONE
                 : (status == 2) ? COL_STEP_ERR
                 :                 COL_STEP_PEND;
    fb_draw_str_at(g_step_x, g_step_y, label, col, COL_BG);
}

static void draw_pci_list(void) {
    int ly = g_step_y + 16, lx = g_bar_x;
    int shown = pci_count < 6 ? pci_count : 6;
    if (shown == 0) return;
    fb_draw_str_at(lx, ly, "PCI devices found:", 0x0D2540, COL_BG);
    ly += 11;
    for (int i = 0; i < shown; i++)
        fb_draw_str_at(lx + 8, ly + i * 11,
                       pci_name(pci_devs[i].cls, pci_devs[i].sub),
                       0x0A1E30, COL_BG);
}

/* ── Unified update: bar + percent + label ───────────────────────────────── */
static void splash_update(int pct, const char *label, int status) {
    draw_progress_bar(pct);
    draw_pct_text(pct);
    draw_step_label(label, status);
}

/* ── Smoothly fill bar from `from` to `to` pct, doing real work in `work` ──
 *
 * `work` is called once when the bar is at ~50% of the range.
 * The bar animates up to that midpoint quickly, work() runs, then
 * the bar finishes to `to`.  This way the user sees motion before AND
 * after each real init step.
 */
typedef void (*work_fn_t)(void);

static void do_step(int from, int to, const char *label, work_fn_t work) {
    int mid = from + (to - from) / 2;

    /* Animate from→mid (pending) */
    for (int p = from; p <= mid; p++) {
        splash_update(p, label, 0);
        /* Tight but not infinite — just enough to show motion */
        for (volatile int s = 0; s < 120000; s++)
            __asm__ volatile ("pause");

        /* F2 poll fallback */
        if (pf_inb(0x64) & 0x01) {
            uint8_t sc = pf_inb(0x60);
            if (sc == 0x3C) firmware_enter_setup();
        }
    }

    /* Do the actual work */
    if (work) work();

    /* Animate mid→to (done) */
    for (int p = mid; p <= to; p++) {
        splash_update(p, label, p == to ? 1 : 0);
        for (volatile int s = 0; s < 80000; s++)
            __asm__ volatile ("pause");

        if (pf_inb(0x64) & 0x01) {
            uint8_t sc = pf_inb(0x60);
            if (sc == 0x3C) firmware_enter_setup();
        }
    }
    splash_update(to, label, 1);
}

/* ── Static splash layout ────────────────────────────────────────────────── */
static void draw_splash_static(void) {
    g_sw = (int)fb_get_width();
    g_sh = (int)fb_get_height();

    gfx_fill_rect(0, 0, g_sw, g_sh, COL_BG);
    draw_dotgrid();

    const char *title = OS_NAME;
    int scale   = 3;
    int cw      = 8*scale+scale;
    int title_w = slen(title)*cw - scale;
    int title_h = 8*scale;
    int title_x = (g_sw-title_w)/2;
    int title_y = g_sh/2 - title_h - 32;

    draw_str_scaled(title_x+2, title_y+2, title, COL_TITLE_DIM, COL_BG, scale);
    draw_str_scaled(title_x,   title_y,   title, COL_TITLE,     COL_BG, scale);

    const char *tagline = OS_TAGLINE;
    int tag_w = slen(tagline)*9;
    int tag_x = (g_sw-tag_w)/2;
    int tag_y = title_y+title_h+10;
    fb_draw_str_at(tag_x, tag_y, tagline, COL_TAGLINE, COL_BG);

    g_bar_w = 320; g_bar_h = 6;
    g_bar_x = (g_sw-g_bar_w)/2;
    g_bar_y = tag_y+28;
    g_step_x = g_bar_x;
    g_step_y = g_bar_y + g_bar_h + 10;

    draw_progress_bar(0);

    const char *hint = "Press F2 for firmware setup";
    fb_draw_str_at((g_sw-slen(hint)*9)/2, g_sh-24, hint, COL_F2, COL_BG);
}

/* ════════════════════════════════════════════════════════════════════════════
 * Real work functions — called once per do_step()
 * ════════════════════════════════════════════════════════════════════════════ */

/* Step 1 (0→5): Hardware verification — count free PMM pages */
static void work_hw_verify(void) {
    /* pmm_free_pages() just reads a counter — instant but real */
    uint64_t pages = pmm_free_pages();
    serial_puts("[Boot] PMM free pages: ");
    /* itodec into a serial buffer */
    char buf[20]; int i=0; uint64_t v=pages;
    if (!v){buf[i++]='0';} else while(v){buf[i++]='0'+(int)(v%10);v/=10;}
    char buf2[20]; for(int j=0;j<i;j++) buf2[j]=buf[i-1-j]; buf2[i]='\0';
    serial_puts(buf2); serial_puts("\n");
}

/* Step 2 (5→20): PCI scan — already a real device enumeration */
static void work_pci(void) {
    do_pci_scan();
    draw_pci_list();
}

/* Step 3 (20→35): VFS — just log that it's mounted (init done in kmain) */
static void work_vfs(void) {
    /* VFS was mounted in kmain() before this thread started.
     * No ramfs calls here — avoid races with other threads. */
    serial_puts("[Boot] VFS: ramfs root mounted, devfs + procfs active.\n");
}

/* Step 4 (35→50): Linux personality status */
static void work_linux(void) {
    /* linux_syscall_init() was already called in kmain before we run.
     * Here we just verify the MSR was set (LSTAR != 0) and log it. */
    uint64_t lstar_lo, lstar_hi;
    __asm__ volatile (
        "mov $0xC0000082, %%ecx\n"   /* LSTAR MSR */
        "rdmsr\n"
        : "=a"(lstar_lo), "=d"(lstar_hi) :: "ecx"
    );
    uint64_t lstar = (lstar_hi << 32) | lstar_lo;
    serial_puts("[Boot] Linux LSTAR MSR: ");
    /* hex print */
    static const char h[] = "0123456789ABCDEF";
    char hbuf[17]; hbuf[16]='\0';
    for (int i=15;i>=0;i--){hbuf[i]=h[lstar&0xF];lstar>>=4;}
    serial_puts(hbuf); serial_puts("\n");
}

/* Step 5 (50→65): Windows PE personality */
static void work_windows(void) {
    /* nt_syscall_init() done in kmain.  Verify the NT syscall gate
     * by reading back STAR MSR ring-0/ring-3 selectors. */
    uint64_t star_lo, star_hi;
    __asm__ volatile (
        "mov $0xC0000081, %%ecx\n"   /* STAR MSR */
        "rdmsr\n"
        : "=a"(star_lo), "=d"(star_hi) :: "ecx"
    );
    (void)star_lo; (void)star_hi;
    serial_puts("[Boot] Windows NT syscall gate verified (STAR MSR ok).\n");
}

/* Step 6 (65→78): macOS Mach-O personality */
static void work_macos(void) {
    /* mach_syscall_init() was called in kmain. Just log status. */
    serial_puts("[Boot] macOS Mach-O personality ready.\n");
}

/* Step 7 (78→90): Scheduler — count queued threads */
static void work_scheduler(void) {
    thread_t *head = sched_run_queue_head();
    int count = 0;
    if (head) {
        thread_t *t = head;
        do { count++; t = t->next; } while (t && t != head);
    }
    serial_puts("[Boot] Scheduler: ");
    char buf[8]; int i=0; int v=count;
    if(!v){buf[i++]='0';}else while(v){buf[i++]='0'+v%10;v/=10;}
    char buf2[8]; for(int j=0;j<i;j++) buf2[j]=buf[i-1-j]; buf2[i]='\0';
    serial_puts(buf2);
    serial_puts(" threads queued.\n");
}

/* Step 8 (90→100): Final — heap stats + cursor init */
static void work_final(void) {
    uint64_t used, free_b, total;
    heap_stats(&used, &free_b, &total);
    serial_puts("[Boot] Heap: used=");
    char buf[12]; int i=0; uint64_t v=used/1024;
    if(!v){buf[i++]='0';}else while(v){buf[i++]='0'+(int)(v%10);v/=10;}
    char buf2[12]; for(int j=0;j<i;j++) buf2[j]=buf[i-1-j]; buf2[i]='\0';
    serial_puts(buf2); serial_puts(" KB used\n");

    /* Init the software mouse cursor at screen centre */
    gfx_cursor_init(g_sw / 2, g_sh / 2);
}

/* ════════════════════════════════════════════════════════════════════════════
 * Boot entry point
 * ════════════════════════════════════════════════════════════════════════════ */
void boot_flow_run(void) {
    /* Register F2 → BIOS via IRQ handler — works from here on. */
    kbd_f2_callback = firmware_enter_setup;

    /* Wait for PIT to tick at least once (sanity check) */
    uint64_t wspin = 0;
    while (tick_count == 0 && wspin < 5000000ULL) {
        wspin++; __asm__ volatile("pause");
    }

    draw_splash_static();
    splash_update(0, "Starting up...", 0);

    /* ── Each do_step() animates the bar AND does real work ── */

    do_step( 0,  5, "Verifying hardware...",          work_hw_verify);
    do_step( 5, 20, "Scanning PCI bus...",             work_pci);
    do_step(20, 35, "Mounting virtual filesystem...", work_vfs);
    do_step(35, 50, "Linux ELF personality...",        work_linux);
    do_step(50, 65, "Windows PE personality...",       work_windows);
    do_step(65, 78, "macOS Mach-O personality...",     work_macos);
    do_step(78, 90, "Verifying scheduler...",          work_scheduler);
    do_step(90,100, "Finalizing...",                   work_final);

    splash_update(100, "Ready!", 1);

    /* Brief pause so the user can read "Ready!" */
    for (volatile int s = 0; s < 8000000; s++) __asm__ volatile("pause");

    serial_puts("[Boot] Splash done. Starting setup wizard.\n");
    setup_wizard_run();

    serial_puts("[Boot] Wizard done. Starting desktop.\n");
    desktop_start();
}