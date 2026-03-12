/*
 * boot_flow.c — OcarinaOs  (Phase 13)
 *
 * Splash screen + PCI scan + progress animation → desktop_start().
 * F2 is now handled globally via kbd_f2_callback (set at the top of
 * boot_flow_run), so it works during the splash AND after desktop starts.
 */

#include "boot_flow.h"
#include "version.h"
#include "fb.h"
#include "gfx.h"
#include "serial.h"
#include "kbd.h"
#include "firmware.h"
#include "desktop/desktop.h"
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

static void draw_step_label(const char *label, int done) {
    gfx_fill_rect(g_step_x, g_step_y, g_bar_w+50, 10, COL_BG);
    fb_draw_str_at(g_step_x, g_step_y, label,
                   done ? COL_STEP_DONE : COL_STEP_PEND, COL_BG);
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

static void update_splash(int pct, const char *label, int done) {
    draw_progress_bar(pct);
    draw_pct_text(pct);
    draw_step_label(label, done);
}

static void draw_splash_static(void) {
    g_sw = (int)fb_get_width();
    g_sh = (int)fb_get_height();

    gfx_fill_rect(0, 0, g_sw, g_sh, COL_BG);
    draw_dotgrid();

    const char *title = OS_NAME;
    int scale  = 3;
    int cw     = 8*scale+scale;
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

/* ── Delay ───────────────────────────────────────────────────────────────── */
static void delay_ticks(uint64_t n) {
    uint64_t spin_max = n * 200000ULL;
    if (spin_max < 1000ULL) spin_max = 1000ULL;
    uint64_t end = tick_count + n;
    volatile uint64_t spin = 0;
    while (spin < spin_max) {
        spin++;
        if (tick_count >= end) break;
        __asm__ volatile("pause");
    }
}

/* ── Animation ───────────────────────────────────────────────────────────── */
static void animate_to(int from, int to, uint64_t ticks,
                       const char *label, int done) {
    if (from >= to) { update_splash(to, label, done); return; }

    int steps = to - from;
    uint64_t spin_per_step = 4000000ULL * ticks / (uint64_t)steps;
    if (spin_per_step < 50000ULL) spin_per_step = 50000ULL;

    uint64_t tick_start = tick_count;
    uint64_t range      = (uint64_t)steps;

    for (int p = from; p <= to; p++) {
        uint64_t tick_target = tick_start + ticks * (uint64_t)(p - from) / range;

        if (tick_count > tick_start) {
            while (tick_count < tick_target)
                __asm__ volatile("pause");
        } else {
            volatile uint64_t spin = 0;
            while (spin < spin_per_step) { spin++; }
        }

        update_splash(p, label, 0);

        /* F2 poll fallback (before IRQ handler takes over) */
        if (pf_inb(0x64) & 0x01) {
            uint8_t sc = pf_inb(0x60);
            if (sc == 0x3C) firmware_enter_setup();
        }
    }
    update_splash(to, label, done);
}

/* ── Boot entry point ────────────────────────────────────────────────────── */
void boot_flow_run(void) {
    /* Register F2 → BIOS globally via IRQ handler.
     * From this point on, F2 works anywhere without polling. */
    kbd_f2_callback = firmware_enter_setup;

    uint64_t wspin = 0;
    while (tick_count == 0 && wspin < 5000000ULL) { wspin++; __asm__ volatile("pause"); }

    draw_splash_static();
    update_splash(0, "Initializing...", 0);

    animate_to(0, 8, 30, "Scanning PCI bus...", 0);
    do_pci_scan();
    animate_to(8, 16, 15, "Scanning PCI bus...", 0);
    draw_pci_list();
    update_splash(16, "PCI scan complete.", 1);
    delay_ticks(18);

    animate_to(16, 35, 45, "Mounting virtual filesystem...", 0);
    update_splash(35, "VFS ready.", 1);
    delay_ticks(15);

    animate_to(35, 55, 30, "Linux ELF personality ready...", 0);
    update_splash(55, "Linux ELF personality ready.", 1);
    delay_ticks(15);

    animate_to(55, 70, 25, "Windows PE personality ready...", 0);
    update_splash(70, "Windows PE personality ready.", 1);
    delay_ticks(15);

    animate_to(70, 85, 25, "macOS Mach-O personality ready...", 0);
    update_splash(85, "macOS Mach-O personality ready.", 1);
    delay_ticks(15);

    animate_to(85, 100, 25, "Starting scheduler...", 0);
    update_splash(100, "Ready!", 1);
    delay_ticks(40);

    serial_puts("[Boot] Splash done. Starting desktop.\n");
    desktop_start();
}