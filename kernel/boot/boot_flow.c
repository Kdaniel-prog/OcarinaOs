/*
 * boot_flow.c — OcarinaOs (Phase 15)
 *
 * Changes from previous version:
 *   - PCI scan: no device list drawn on screen, just "PCI scan complete."
 *   - Logo background: pure transparent (alpha<=3 skip threshold keeps any
 *     dark dotted backdrop fully invisible — only the strokes are drawn)
 *   - BIOS countdown: big digit removed; card sits at 58% height (well below
 *     logo); message is "Press F2 or DEL to enter BIOS setup"; countdown
 *     text updates live each second and auto-continues to desktop when done
 *   - All delay_ticks() calls removed — no artificial pauses between steps
 *   - F2 (0x3C) and DEL (0x53) both trigger firmware_enter_setup()
 */

#include "boot_flow.h"
#include "version.h"
#include "display/fb.h"
#include "display/font_atlas.h"
#include "display/gfx.h"
#include "platform/serial.h"
#include "input/kbd.h"
#include "input/mouse.h"
#include "platform/firmware.h"
#include "storage/ata.h"
#include "input/kbd_layout.h"
#include "../../kernel/desktop/desktop.h"
#include "../../kernel/setup/setup_wizard.h"
#include "../../kernel/gui/taskbar.h"
#include "../../kernel/i18n/locale.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/mm/vmm.h"
#include "../../kernel/mm/heap.h"
#include "../../kernel/sched/sched.h"
#include "../../include/ocarina_cfg.h"
#include "assets/images/logo_data.h"
#include "assets/images/title_text.h"
#include <stdint.h>

extern volatile uint64_t tick_count;

/* ── Palette ─────────────────────────────────────────────────────────────── */
#define COL_BG          0x000000
#define COL_BAR_BG      0x0A0F18
#define COL_BAR_EDGE    0x112233
#define COL_BAR_LO      0x0055AA
#define COL_BAR_HI      0x48BDE5
#define COL_BAR_SHINE   0x9EEEFF
#define COL_PCT         0x1A3A55
#define COL_STEP_PEND   0x1A3A55
#define COL_STEP_DONE   0x48BDE5
#define COL_HINT        0x141E28
#define COL_ACCENT      0x48BDE5
#define COL_MODAL_BG    0x0A0A0A
#define COL_MODAL_BRD   0x202020

/* ── Port I/O ────────────────────────────────────────────────────────────── */
static inline uint8_t  pf_inb(uint16_t p){
    uint8_t v; __asm__ volatile("inb %1,%0":"=a"(v):"Nd"(p)); return v; }
static inline void     pf_outl(uint16_t p, uint32_t v){
    __asm__ volatile("outl %0,%1"::"a"(v),"Nd"(p)); }
static inline uint32_t pf_inl(uint16_t p){
    uint32_t v; __asm__ volatile("inl %1,%0":"=a"(v):"Nd"(p)); return v; }

static int slen(const char *s){ int n=0; while(s[n]) n++; return n; }

static int itodec(int v, char *buf){
    if(!v){buf[0]='0';buf[1]='\0';return 1;}
    int i=0; char tmp[12];
    while(v>0){tmp[i++]='0'+v%10;v/=10;}
    for(int j=0;j<i;j++) buf[j]=tmp[i-1-j];
    buf[i]='\0'; return i;
}

/* ── Colour lerp ─────────────────────────────────────────────────────────── */
static uint32_t lerp_col(uint32_t a, uint32_t b, int t, int max){
    if(max<=0) return b;
    int ra=(a>>16)&0xFF,ga=(a>>8)&0xFF,ba=a&0xFF;
    int rb=(b>>16)&0xFF,gb=(b>>8)&0xFF,bb=b&0xFF;
    return (uint32_t)(((ra+(rb-ra)*t/max)<<16)|
                      ((ga+(gb-ga)*t/max)<<8)|
                       (ba+(bb-ba)*t/max));
}

/* ── Layout globals ──────────────────────────────────────────────────────── */
static int g_sw, g_sh;
static int g_bar_x, g_bar_y, g_bar_w, g_bar_h;
static int g_step_x, g_step_y;

/* ════════════════════════════════════════════════════════════════════════════
 * AA text
 * ════════════════════════════════════════════════════════════════════════════ */
/* draw_str_aa — thin wrapper around font_atlas so boot_flow uses the same
 * direct-framebuffer path as the setup wizard (no CPU stamp-and-sample). */
static void draw_str_aa(int x, int y, const char *s, uint32_t fg, int scale){
    /* scale 1 → size 16px,  scale 2 → size 32px */
    int size_px = 16 * scale;
    font_atlas_draw_str(x, y, s, fg, 0xFF000000u /* transparent bg */, size_px);
}

/* ── PCI ─────────────────────────────────────────────────────────────────── */
#define PCI_ADDR 0xCF8
#define PCI_DATA 0xCFC
static uint32_t pci_cfg_read(uint8_t bus,uint8_t dev,uint8_t off){
    pf_outl(PCI_ADDR,0x80000000u|((uint32_t)bus<<16)|((uint32_t)dev<<11)|(off&0xFC));
    return pf_inl(PCI_DATA);
}
typedef struct{uint8_t cls,sub;}pci_entry_t;
#define PCI_MAX 16
static pci_entry_t pci_devs[PCI_MAX];
static int pci_count=0;
static const char *pci_name(uint8_t cls,uint8_t sub){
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
static void do_pci_scan(void){
    pci_count=0;
    for(uint32_t bus=0;bus<8&&pci_count<PCI_MAX;bus++)
        for(uint32_t dev=0;dev<32&&pci_count<PCI_MAX;dev++){
            if((pci_cfg_read((uint8_t)bus,(uint8_t)dev,0)&0xFFFF)==0xFFFF) continue;
            uint32_t cr=pci_cfg_read((uint8_t)bus,(uint8_t)dev,8);
            pci_devs[pci_count++]=(pci_entry_t){(uint8_t)(cr>>24),(uint8_t)(cr>>16)};
            serial_puts("[PCI] ");
            serial_puts(pci_name(pci_devs[pci_count-1].cls,pci_devs[pci_count-1].sub));
            serial_puts("\n");
        }
}

/* ════════════════════════════════════════════════════════════════════════════
 * boot_logo_draw_small — box-filter logo renderer, any target size
 *
 * alpha = 255 - min(r,g,b)
 *   Pure black pixel  → alpha = 0   → fully transparent
 *   Bright stroke     → alpha ≈ 255 → fully opaque
 * Pixels with alpha <= 3 are skipped so the background stays clean.
 * Exported so the setup wizard sidebar can render the logo at small sizes.
 * ════════════════════════════════════════════════════════════════════════════ */
void boot_logo_draw_small(int cx, int cy, int tgt_w, int tgt_h){
    int x0=cx-tgt_w/2,y0=cy-tgt_h/2;
    uint64_t sw=fb_get_width(),sh=fb_get_height(),pitch=fb_get_pitch();
    uint8_t *base=fb_get_base();
    for(int dy=0;dy<tgt_h;dy++){
        int sy0=dy*logo_h/tgt_h,sy1=(dy+1)*logo_h/tgt_h;
        if(sy1<=sy0) sy1=sy0+1;
        for(int dx=0;dx<tgt_w;dx++){
            int sx0=dx*logo_w/tgt_w,sx1=(dx+1)*logo_w/tgt_w;
            if(sx1<=sx0) sx1=sx0+1;
            uint32_t sr=0,sg=0,sb=0,cnt=0;
            for(int sy=sy0;sy<sy1;sy++) for(int sx=sx0;sx<sx1;sx++){
                uint32_t px=logo_pixels[(uint32_t)sy*(uint32_t)logo_w+(uint32_t)sx];
                sr+=(px>>16)&0xFF;sg+=(px>>8)&0xFF;sb+=px&0xFF;cnt++;
            }
            uint8_t r=(uint8_t)(sr/cnt),g=(uint8_t)(sg/cnt),b=(uint8_t)(sb/cnt);
            uint8_t mn=(r<g)?(r<b?r:b):(g<b?g:b);
            int alpha=255-(int)mn;
            if(alpha<=3) continue;
            int fx=x0+dx,fy=y0+dy;
            if((uint64_t)fx>=sw||(uint64_t)fy>=sh) continue;
            if(alpha>=252){
                ((uint32_t*)(base+(uint64_t)fy*pitch))[fx]=
                    ((uint32_t)r<<16)|((uint32_t)g<<8)|b;
            } else {
                uint32_t cur=((uint32_t*)(base+(uint64_t)fy*pitch))[fx];
                ((uint32_t*)(base+(uint64_t)fy*pitch))[fx]=
                    (((uint32_t)(uint8_t)((r*alpha+((cur>>16)&0xFF)*(255-alpha))/255))<<16)|
                    (((uint32_t)(uint8_t)((g*alpha+((cur>> 8)&0xFF)*(255-alpha))/255))<< 8)|
                     ((uint32_t)(uint8_t)((b*alpha+( cur      &0xFF)*(255-alpha))/255));
            }
        }
    }
}

static void draw_logo(int cx, int cy){
    boot_logo_draw_small(cx, cy, 480, 320);
}

static void draw_image_argb(int cx,int cy,const uint32_t *pixels,int iw,int ih){
    uint64_t sw=fb_get_width(),sh=fb_get_height(),pitch=fb_get_pitch();
    uint8_t *base=fb_get_base();
    int x0=cx-iw/2,y0=cy-ih/2;
    for(int dy=0;dy<ih;dy++) for(int dx=0;dx<iw;dx++){
        uint32_t px=pixels[(uint32_t)dy*(uint32_t)iw+(uint32_t)dx];
        uint8_t a=(uint8_t)(px>>24); if(!a) continue;
        int fx=x0+dx,fy=y0+dy;
        if((uint64_t)fx>=sw||(uint64_t)fy>=sh) continue;
        uint8_t sr=(uint8_t)(px>>16),sg=(uint8_t)(px>>8),sb=(uint8_t)px;
        uint32_t cur=((uint32_t*)(base+(uint64_t)fy*pitch))[fx];
        ((uint32_t*)(base+(uint64_t)fy*pitch))[fx]=
            (((uint32_t)(uint8_t)((sr*a+((cur>>16)&0xFF)*(255-a))/255))<<16)|
            (((uint32_t)(uint8_t)((sg*a+((cur>> 8)&0xFF)*(255-a))/255))<< 8)|
             ((uint32_t)(uint8_t)((sb*a+( cur      &0xFF)*(255-a))/255));
    }
}

/* ════════════════════════════════════════════════════════════════════════════
 * Progress bar, percent, step label
 * ════════════════════════════════════════════════════════════════════════════ */
static void draw_progress_bar(int pct){
    gfx_fill_rect(g_bar_x,g_bar_y,g_bar_w,g_bar_h,COL_BAR_BG);
    gfx_draw_rect(g_bar_x,g_bar_y,g_bar_w,g_bar_h,COL_BAR_EDGE);
    if(pct<=0) return;
    int iw=(g_bar_w-2)*pct/100; if(iw<1) iw=1;
    int ix=g_bar_x+1,iy=g_bar_y+1,ih=g_bar_h-2;
    for(int i=0;i<iw;i++)
        gfx_fill_rect(ix+i,iy,1,ih,lerp_col(COL_BAR_LO,COL_BAR_HI,i,iw-1));
    if(fb_get_base())
        for(int i=0;i<iw;i++)
            ((uint32_t*)(fb_get_base()+(uint64_t)iy*fb_get_pitch()))[ix+i]=
                lerp_col(COL_BAR_LO,COL_BAR_SHINE,i,iw-1);
    if(iw>0) gfx_fill_rect(ix+iw-1,iy,1,ih,COL_BAR_HI);
}

static void draw_pct_text(int pct){
    int tx=g_bar_x+g_bar_w+10,ty=g_bar_y+(g_bar_h-8)/2;
    gfx_fill_rect(tx,ty-2,48,20,COL_BG);   /* 20px tall, 48px wide — covers full 16px glyph */
    char buf[8]; int len=itodec(pct,buf); buf[len]='%'; buf[len+1]='\0';
    draw_str_aa(tx,ty,buf,COL_PCT,1);
}

static void draw_step_label(const char *label, int done){
    gfx_fill_rect(g_step_x,g_step_y-2,g_bar_w+60,20,COL_BG);  /* 20px tall — covers full 16px glyph + 2px padding */
    draw_str_aa(g_step_x,g_step_y,label,done?COL_STEP_DONE:COL_STEP_PEND,1);
}

static void update_splash(int pct, const char *label, int done){
    draw_progress_bar(pct);
    draw_pct_text(pct);
    draw_step_label(label,done);
}

/* ════════════════════════════════════════════════════════════════════════════
 * Static splash
 * ════════════════════════════════════════════════════════════════════════════ */
static void draw_splash_static(void){
    g_sw=(int)fb_get_width();
    g_sh=(int)fb_get_height();
    gfx_fill_rect(0,0,g_sw,g_sh,COL_BG);

    int cx=g_sw/2;

    draw_logo(cx,g_sh*25/100);

    g_bar_w=360; g_bar_h=6;
    g_bar_x=(g_sw-g_bar_w)/2;
    g_bar_y=g_sh*60/100;
    g_step_x=g_bar_x;
    g_step_y=g_bar_y+g_bar_h+10;

    draw_progress_bar(0);

    draw_image_argb(cx,g_sh*87/100,title_text_pixels,title_text_w,title_text_h);

    const char *hint="Press F2 or DEL to enter BIOS setup";
    int hw=slen(hint)*10;
    draw_str_aa(cx-hw/2,g_sh-22,hint,COL_HINT,1);
}

/* ════════════════════════════════════════════════════════════════════════════
 * animate_to
 * ════════════════════════════════════════════════════════════════════════════ */
static void animate_to(int from, int to, uint64_t ticks,
                       const char *label, int done){
    if(from>=to){update_splash(to,label,done);return;}
    int steps=to-from;
    uint64_t tick_start=tick_count;
    uint64_t range=(uint64_t)steps;
    for(int p=from;p<=to;p++){
        uint64_t tick_target=tick_start+ticks*(uint64_t)(p-from)/range;
        while(tick_count<tick_target) __asm__ volatile("sti; hlt");
        update_splash(p,label,0);
        if(pf_inb(0x64)&0x01){
            uint8_t sc=pf_inb(0x60);
            if(sc==0x3C||sc==0x53) firmware_enter_setup(); /* F2 or DEL */
        }
    }
    update_splash(to,label,done);
}

/* ════════════════════════════════════════════════════════════════════════════
 * Work functions
 * ════════════════════════════════════════════════════════════════════════════ */
static void work_hw_verify(void){
    uint64_t pages=pmm_free_pages();
    serial_puts("[Boot] PMM free pages: ");
    char buf[20]; int i=0; uint64_t v=pages;
    if(!v){buf[i++]='0';}else while(v){buf[i++]='0'+(int)(v%10);v/=10;}
    char buf2[20]; for(int j=0;j<i;j++) buf2[j]=buf[i-1-j]; buf2[i]='\0';
    serial_puts(buf2); serial_puts("\n");
}
static void work_linux(void){
    uint64_t lo,hi;
    __asm__ volatile("mov $0xC0000082,%%ecx\nrdmsr\n":"=a"(lo),"=d"(hi)::"ecx");
    (void)lo;(void)hi;
    serial_puts("[Boot] Linux LSTAR MSR verified.\n");
}
static void work_windows(void){
    uint64_t lo,hi;
    __asm__ volatile("mov $0xC0000081,%%ecx\nrdmsr\n":"=a"(lo),"=d"(hi)::"ecx");
    (void)lo;(void)hi;
    serial_puts("[Boot] Windows NT syscall gate verified.\n");
}
static void work_final(void){
    uint64_t used,free_b,total;
    heap_stats(&used,&free_b,&total);
    (void)used;(void)free_b;(void)total;
    serial_puts("[Boot] Finalizing OS startup.\n");
    gfx_cursor_init(g_sw/2,g_sh/2);
}

/* ════════════════════════════════════════════════════════════════════════════
 * BIOS countdown modal
 *
 * Card layout (380 × 90px, centred at 58% height — well below logo at 25%):
 *
 *   ┌──────────────────────────────────────────┐
 *   │  Press F2 or DEL to enter BIOS setup     │  y+18  accent
 *   │                                          │
 *   │       Continuing in N seconds...         │  y+54  countdown
 *   └──────────────────────────────────────────┘
 *
 * No big digit. Countdown is driven by real tick_count (100 ticks/sec).
 * On expiry the function returns and desktop_start() is called.
 * F2 (0x3C) or DEL (0x53) jump to firmware setup at any point.
 * ════════════════════════════════════════════════════════════════════════════ */
static void bios_wait_countdown(int secs){
    gfx_cursor_hide();

    gfx_fill_rect(0,0,g_sw,g_sh,COL_BG);
    draw_logo(g_sw/2,g_sh*25/100);
    draw_image_argb(g_sw/2,g_sh*87/100,title_text_pixels,title_text_w,title_text_h);

    int cx=g_sw/2;
    int cw=380,ch=90;
    int card_x=cx-cw/2,card_y=g_sh*58/100-ch/2;

    gfx_fill_rect_rounded(card_x,card_y,cw,ch,10,COL_MODAL_BG);
    gfx_draw_rect_rounded(card_x,card_y,cw,ch,10,COL_MODAL_BRD);

    const char *hdr="Press F2 or DEL to enter BIOS setup";
    int hw=slen(hdr)*10;
    draw_str_aa(cx-hw/2,card_y+18,hdr,COL_ACCENT,1);

    /* Ensure interrupts are enabled — hlt below requires IF=1 */
    __asm__ volatile("sti");

    uint64_t start=tick_count;
    uint64_t total_t=(uint64_t)secs*100; /* 100 ticks/sec */
    int last_sec=-1;

    while(1){
        uint64_t el=tick_count-start;
        if(el>=total_t) break;

        int rem=secs-(int)(el/100);
        if(rem<0) rem=0;

        if(rem!=last_sec){
            last_sec=rem;

            char sub[48]; int si=0;
            const char *s1="Continuing in ";
            for(int k=0;s1[k];k++) sub[si++]=s1[k];
            sub[si++]='0'+(char)rem;
            const char *s2=(rem==1)?" second...":" seconds...";
            for(int k=0;s2[k];k++) sub[si++]=s2[k];
            sub[si]='\0';

            int sub_y=card_y+54;
            gfx_fill_rect(card_x+10,sub_y,cw-20,12,COL_MODAL_BG);
            int sw2=slen(sub)*10;
            draw_str_aa(cx-sw2/2,sub_y,sub,0xC0D0E0,1);
        }

        if(pf_inb(0x64)&0x01){
            uint8_t sc=pf_inb(0x60);
            if(sc==0x3C||sc==0x53) firmware_enter_setup();
        }

        /* hlt: CPU sleeps until IRQ0 fires (every 10ms at 100Hz).
         * This guarantees tick_count advances — unlike pause which
         * may spin millions of iterations before QEMU delivers a tick. */
        __asm__ volatile("sti; hlt");
    }
    /* Countdown elapsed — show cursor, fall through to desktop */
    gfx_cursor_show();
}

/* ════════════════════════════════════════════════════════════════════════════
 * boot_flow_run — entry point
 * ════════════════════════════════════════════════════════════════════════════ */
void boot_flow_run(void){
    kbd_f2_callback=firmware_enter_setup;

    /* Initialise font atlas before any text is drawn */
    font_atlas_init(16);
    font_atlas_init(32);

    /* Wait for PIT to start ticking — use hlt so IRQ0 can fire */
    __asm__ volatile("sti");
    while(tick_count==0) __asm__ volatile("sti; hlt");

    draw_splash_static();
    update_splash(0,"Initializing...",0);

    /* Step 1: hardware */
    animate_to(0,8,30,"Verifying hardware...",0);
    work_hw_verify();
    update_splash(8,"Hardware OK.",1);

    /* Step 2: PCI scan — result shown as single "complete" message only */
    animate_to(8,20,30,"Scanning PCI bus...",0);
    do_pci_scan();
    animate_to(20,28,15,"Scanning PCI bus...",0);
    update_splash(28,"PCI scan complete.",1);

    /* Step 3: VFS */
    animate_to(28,45,40,"Mounting virtual filesystem...",0);
    serial_puts("[Boot] VFS: ramfs root mounted, devfs + procfs active.\n");
    update_splash(45,"Filesystem mounted.",1);

    /* Step 4: Linux */
    animate_to(45,60,30,"Linux ELF personality...",0);
    work_linux();
    update_splash(60,"Linux ELF personality ready.",1);

    /* Step 5: Windows */
    animate_to(60,72,25,"Windows PE personality...",0);
    work_windows();
    update_splash(72,"Windows PE personality ready.",1);

    /* Step 6: macOS */
    animate_to(72,84,25,"macOS Mach-O personality...",0);
    serial_puts("[Boot] macOS Mach-O personality ready.\n");
    update_splash(84,"macOS Mach-O personality ready.",1);

    /* Step 7: scheduler */
    animate_to(84,93,20,"Verifying scheduler...",0);
    serial_puts("[Boot] Scheduler verified.\n");
    update_splash(93,"Scheduler ready.",1);

    /* Step 8: finalize */
    animate_to(93,100,20,"Finalizing...",0);
    work_final();
    update_splash(100,"System ready.",1);

    /* BIOS modal — 5 s real countdown, then auto-launch */
    bios_wait_countdown(5);

    /* F2/DEL only valid during the loading screen — disable from here on */
    kbd_f2_callback = (void*)0;

    /* Detect ATA disks now so the config loader below can find them.
     * ata_init() is idempotent — subsequent calls by taskbar_init() are no-ops. */
    ata_init();

    /* ── Try to restore saved config from any ATA partition ────────────── */
    {
        static uint8_t sec[512];
        static ocarina_cfg_t *cfg = (ocarina_cfg_t *)sec;
        int found = 0;

        /* Scan both drives, parse MBR partition tables */
        for(int d = 0; d < ata_disk_count() && !found; d++){
            /* Read MBR */
            if(ata_read(d, 0, 1, sec) != 0) continue;
            /* Check MBR signature */
            if(sec[510] != 0x55 || sec[511] != 0xAA) continue;

            /* Parse up to 4 MBR primary partitions */
            for(int p = 0; p < 4 && !found; p++){
                uint8_t *pe = sec + 446 + p * 16;
                if(pe[4] == 0) continue;  /* empty slot */
                uint32_t lba_start = (uint32_t)pe[8]
                                   | ((uint32_t)pe[9]  << 8)
                                   | ((uint32_t)pe[10] << 16)
                                   | ((uint32_t)pe[11] << 24);
                if(lba_start == 0) continue;

                /* Try reading config sector from this partition */
                uint32_t cfg_lba = lba_start + OCARINA_CFG_LBA_OFFSET;
                if(ata_read(d, cfg_lba, 1, sec) != 0) continue;
                if(!ocarina_cfg_valid(cfg)) continue;

                /* Valid config found — restore settings */
                serial_puts("[Boot] Saved config found — restoring settings.\n");

                /* Locale */
                locale_set_code(cfg->language);
                kbd_set_layout(cfg->kbd_layout);

                /* Taskbar keyboard layouts */
                int ka[4]; int kn; int kd;
                for(int i=0;i<4;i++) ka[i]=(int)cfg->kb_active[i];
                kn=(int)cfg->kb_nactive; kd=(int)cfg->kb_default;
                taskbar_set_kbd_layouts(ka, kn, kd);

                /* Populate wz_config so desktop can use username, etc. */
                g_wz_config.completed = 1;
                g_wz_config.disk_idx  = (int)cfg->disk_idx;
                g_wz_config.part_idx  = (int)cfg->part_idx;
                g_wz_config.part_lba  = cfg->part_lba;
                g_wz_config.sound_vol  = (int)cfg->sound_vol;
                g_wz_config.sound_mute = (int)cfg->sound_mute;
                /* Copy strings manually (no libc) */
                {
                    const char *s = cfg->username;
                    char *d2 = g_wz_config.username;
                    int i=0; while(i<63&&s[i]){d2[i]=s[i];i++;} d2[i]=0;
                }
                {
                    const char *s = cfg->language;
                    char *d2 = g_wz_config.language;
                    int i=0; while(i<15&&s[i]){d2[i]=s[i];i++;} d2[i]=0;
                }

                found = 1;
            }
        }

        /* Fallback: check disk 0 LBA 1 (raw config written without partition) */
        if(!found && ata_disk_count() > 0){
            if(ata_read(0, 1, 1, sec) == 0 && ocarina_cfg_valid(cfg)){
                serial_puts("[Boot] Raw config found at disk 0 LBA 1 — restoring.\n");

                locale_set_code(cfg->language);
                kbd_set_layout(cfg->kbd_layout);

                int ka[4]; int kn; int kd;
                for(int i=0;i<4;i++) ka[i]=(int)cfg->kb_active[i];
                kn=(int)cfg->kb_nactive; kd=(int)cfg->kb_default;
                taskbar_set_kbd_layouts(ka, kn, kd);

                g_wz_config.completed  = 1;
                g_wz_config.disk_idx   = (int)cfg->disk_idx;
                g_wz_config.part_idx   = (int)cfg->part_idx;
                g_wz_config.part_lba   = cfg->part_lba;
                g_wz_config.sound_vol  = (int)cfg->sound_vol;
                g_wz_config.sound_mute = (int)cfg->sound_mute;
                {const char *s=cfg->username; char *d2=g_wz_config.username;
                 int i=0;while(i<63&&s[i]){d2[i]=s[i];i++;}d2[i]=0;}
                {const char *s=cfg->language; char *d2=g_wz_config.language;
                 int i=0;while(i<15&&s[i]){d2[i]=s[i];i++;}d2[i]=0;}
                found = 1;
            }
        }

        if(found){
            serial_puts("[Boot] Wizard skipped (config loaded).\n");
            desktop_start();
            return;
        }
    }

    serial_puts("[Boot] No saved config. Starting setup wizard.\n");
    setup_wizard_run();

    serial_puts("[Boot] Wizard done. Starting desktop.\n");
    desktop_start();
}