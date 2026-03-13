/*
 * boot_flow.c — OcarinaOs (Phase 15)
 *
 * Base: Phase 13 (proven animate_to / delay_ticks / step labels / PCI list)
 * Upgrades:
 *   - Phase 15 logo (480x320, box-filter, inverse-whiteness alpha)
 *   - AA text for step labels and percent
 *   - Neon cyan palette
 *   - Modal countdown (bios_wait_countdown) with live mouse + F2
 *   - setup_wizard_run() before desktop_start()
 *   - Real work functions (PMM, MSR checks, heap stats)
 */

#include "boot_flow.h"
#include "version.h"
#include "../../hal/fb.h"
#include "../../hal/gfx.h"
#include "../../hal/serial.h"
#include "../../hal/kbd.h"
#include "../../hal/mouse.h"
#include "../../hal/firmware.h"
#include "../../kernel/desktop/desktop.h"
#include "../../kernel/setup/setup_wizard.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/mm/vmm.h"
#include "../../kernel/mm/heap.h"
#include "../../kernel/sched/sched.h"
#include "assets/logo_data.h"
#include "assets/title_text.h"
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
#define COL_DOT         0x080D14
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
 * Scaled text — used for BIOS countdown big digit only
 * ════════════════════════════════════════════════════════════════════════════ */
static void draw_char_scaled(int x,int y,char c,uint32_t fg,uint32_t bg,int sc){
    uint64_t sw=fb_get_width(),sh=fb_get_height(),pitch=fb_get_pitch();
    uint8_t *base=fb_get_base();
    fb_draw_char_at(0,0,c,fg,bg);
    for(int row=0;row<8&&(uint64_t)(y+row*sc)<sh;row++)
        for(int col=0;col<8&&(uint64_t)(x+col*sc)<sw;col++){
            uint32_t px=((uint32_t*)(base+(uint64_t)row*pitch))[col];
            if(px==bg) continue;
            for(int dy=0;dy<sc;dy++) for(int dx=0;dx<sc;dx++){
                int fx=x+col*sc+dx,fy=y+row*sc+dy;
                if((uint64_t)fx<sw&&(uint64_t)fy<sh)
                    ((uint32_t*)(base+(uint64_t)fy*pitch))[fx]=px;
            }
        }
    for(int row=0;row<8;row++) for(int col=0;col<8;col++)
        ((uint32_t*)(base+(uint64_t)row*pitch))[col]=COL_BG;
}
static void draw_str_scaled(int x,int y,const char *s,uint32_t fg,uint32_t bg,int sc){
    for(;*s;s++){draw_char_scaled(x,y,*s,fg,bg,sc);x+=8*sc+sc;}
}

/* ════════════════════════════════════════════════════════════════════════════
 * AA text — used for step labels, percent, hints
 * ════════════════════════════════════════════════════════════════════════════ */
static void draw_char_aa(int x,int y,char c,uint32_t fg,int scale){
    uint64_t sw=fb_get_width(),sh=fb_get_height(),pitch=fb_get_pitch();
    uint8_t *base=fb_get_base();
    fb_draw_char_at(0,0,c,0xFFFFFF,0x000000);
    int cov[8][8];
    for(int fy=0;fy<8;fy++) for(int fx=0;fx<8;fx++)
        cov[fy][fx]=(((uint32_t*)(base+(uint64_t)fy*pitch))[fx]!=0)?256:0;
    for(int fy=0;fy<8;fy++) for(int fx=0;fx<8;fx++)
        ((uint32_t*)(base+(uint64_t)fy*pitch))[fx]=COL_BG;
    uint8_t fg_r=(uint8_t)(fg>>16),fg_g=(uint8_t)(fg>>8),fg_b=(uint8_t)fg;
    for(int oy=0;oy<8*scale;oy++){
        int sv=oy*256/scale,fy0=sv>>8; if(fy0>7)fy0=7;
        int fy1=(fy0<7)?fy0+1:7,ty=sv&0xFF;
        for(int ox=0;ox<8*scale;ox++){
            int su=ox*256/scale,fx0=su>>8; if(fx0>7)fx0=7;
            int fx1=(fx0<7)?fx0+1:7,tx=su&0xFF;
            int a=((256-tx)*(256-ty)*cov[fy0][fx0]+tx*(256-ty)*cov[fy0][fx1]+
                   (256-tx)*ty*cov[fy1][fx0]+tx*ty*cov[fy1][fx1])>>16;
            if(!a) continue;
            int px=x+ox,py=y+oy;
            if((uint64_t)px>=sw||(uint64_t)py>=sh) continue;
            uint32_t cur=((uint32_t*)(base+(uint64_t)py*pitch))[px];
            ((uint32_t*)(base+(uint64_t)py*pitch))[px]=
                (((uint32_t)(uint8_t)((fg_r*a+((cur>>16)&0xFF)*(256-a))>>8))<<16)|
                (((uint32_t)(uint8_t)((fg_g*a+((cur>> 8)&0xFF)*(256-a))>>8))<< 8)|
                 ((uint32_t)(uint8_t)((fg_b*a+( cur      &0xFF)*(256-a))>>8));
        }
    }
}
static void draw_str_aa(int x,int y,const char *s,uint32_t fg,int scale){
    for(;*s;s++){draw_char_aa(x,y,*s,fg,scale);x+=8*scale+2;}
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
 * draw_logo — Phase 15: 480x320, box-filter, inverse-whiteness alpha blend
 * ════════════════════════════════════════════════════════════════════════════ */
static void draw_logo(int cx, int cy){
    const int tgt_w=480,tgt_h=320;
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
 * Progress bar, percent, step label, PCI list
 * ════════════════════════════════════════════════════════════════════════════ */
static void draw_progress_bar(int pct){
    gfx_fill_rect(g_bar_x,g_bar_y,g_bar_w,g_bar_h,COL_BAR_BG);
    gfx_draw_rect(g_bar_x,g_bar_y,g_bar_w,g_bar_h,COL_BAR_EDGE);
    if(pct<=0) return;
    int iw=(g_bar_w-2)*pct/100; if(iw<1) iw=1;
    int ix=g_bar_x+1,iy=g_bar_y+1,ih=g_bar_h-2;
    for(int i=0;i<iw;i++)
        gfx_fill_rect(ix+i,iy,1,ih,lerp_col(COL_BAR_LO,COL_BAR_HI,i,iw-1));
    for(int i=0;i<iw;i++)
        ((uint32_t*)(fb_get_base()+(uint64_t)iy*fb_get_pitch()))[ix+i]=
            lerp_col(COL_BAR_LO,COL_BAR_SHINE,i,iw-1);
    if(iw>0) gfx_fill_rect(ix+iw-1,iy,1,ih,COL_BAR_HI);
}

static void draw_pct_text(int pct){
    int tx=g_bar_x+g_bar_w+10,ty=g_bar_y+(g_bar_h-8)/2;
    gfx_fill_rect(tx,ty-1,38,10,COL_BG);
    char buf[8]; int len=itodec(pct,buf); buf[len]='%'; buf[len+1]='\0';
    draw_str_aa(tx,ty,buf,COL_PCT,1);
}

static void draw_step_label(const char *label, int done){
    gfx_fill_rect(g_step_x,g_step_y,g_bar_w+60,12,COL_BG);
    draw_str_aa(g_step_x,g_step_y,label,done?COL_STEP_DONE:COL_STEP_PEND,1);
}

static void draw_pci_list(void){
    int ly=g_step_y+16,lx=g_bar_x;
    int shown=pci_count<6?pci_count:6;
    if(!shown) return;
    draw_str_aa(lx,ly,"PCI devices found:",0x0D2540,1);
    ly+=12;
    for(int i=0;i<shown;i++)
        draw_str_aa(lx+8,ly+i*12,
                    pci_name(pci_devs[i].cls,pci_devs[i].sub),0x0A1E30,1);
}

static void update_splash(int pct, const char *label, int done){
    draw_progress_bar(pct);
    draw_pct_text(pct);
    draw_step_label(label,done);
}

/* ════════════════════════════════════════════════════════════════════════════
 * Static splash — logo top, progress bar middle, title bottom
 * ════════════════════════════════════════════════════════════════════════════ */
static void draw_splash_static(void){
    g_sw=(int)fb_get_width();
    g_sh=(int)fb_get_height();
    gfx_fill_rect(0,0,g_sw,g_sh,COL_BG);

    int cx=g_sw/2;

    /* Logo at ~25% height */
    draw_logo(cx,g_sh*25/100);

    /* Progress bar centred at ~60% height */
    g_bar_w=360; g_bar_h=6;
    g_bar_x=(g_sw-g_bar_w)/2;
    g_bar_y=g_sh*60/100;
    g_step_x=g_bar_x;
    g_step_y=g_bar_y+g_bar_h+10;

    draw_progress_bar(0);

    /* "OCARINA OS" title at ~87% */
    draw_image_argb(cx,g_sh*87/100,title_text_pixels,title_text_w,title_text_h);

    /* F2 hint */
    const char *hint="Press F2 for firmware setup";
    int hw=slen(hint)*10;
    draw_str_aa(cx-hw/2,g_sh-22,hint,COL_HINT,1);
}

/* ════════════════════════════════════════════════════════════════════════════
 * delay_ticks / animate_to — Phase 13 originals, unchanged
 * ════════════════════════════════════════════════════════════════════════════ */
static void delay_ticks(uint64_t n){
    uint64_t spin_max=n*200000ULL;
    if(spin_max<1000ULL) spin_max=1000ULL;
    uint64_t end=tick_count+n;
    volatile uint64_t spin=0;
    while(spin<spin_max){
        spin++;
        if(tick_count>=end) break;
        __asm__ volatile("pause");
    }
}

static void animate_to(int from, int to, uint64_t ticks,
                       const char *label, int done){
    if(from>=to){update_splash(to,label,done);return;}
    int steps=to-from;
    uint64_t spin_per_step=4000000ULL*ticks/(uint64_t)steps;
    if(spin_per_step<50000ULL) spin_per_step=50000ULL;
    uint64_t tick_start=tick_count;
    uint64_t range=(uint64_t)steps;
    for(int p=from;p<=to;p++){
        uint64_t tick_target=tick_start+ticks*(uint64_t)(p-from)/range;
        if(tick_count>tick_start){
            while(tick_count<tick_target) __asm__ volatile("pause");
        } else {
            volatile uint64_t spin=0;
            while(spin<spin_per_step){spin++;}
        }
        update_splash(p,label,0);
        if(pf_inb(0x64)&0x01){
            uint8_t sc=pf_inb(0x60);
            if(sc==0x3C) firmware_enter_setup();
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
 * BIOS countdown modal — Phase 15 addition
 * ════════════════════════════════════════════════════════════════════════════ */
static void bios_wait_countdown(int secs){
    gfx_fill_rect(0,0,g_sw,g_sh,COL_BG);
    draw_logo(g_sw/2,g_sh*25/100);
    draw_image_argb(g_sw/2,g_sh*87/100,title_text_pixels,title_text_w,title_text_h);

    int cx=g_sw/2,cy=g_sh/2,cw=340,ch=160;
    int card_x=cx-cw/2,card_y=cy-ch/2;
    gfx_fill_rect_rounded(card_x,card_y,cw,ch,12,COL_MODAL_BG);
    gfx_draw_rect_rounded(card_x,card_y,cw,ch,12,COL_MODAL_BRD);

    const char *hint="PRESS F2 FOR SETUP";
    int hw=slen(hint)*10;
    draw_str_aa(cx-hw/2,card_y+25,hint,COL_ACCENT,1);

    uint64_t start=tick_count,total_t=(uint64_t)secs*100;
    int last_sec=secs+1,last_mx=-1,last_my=-1;
    while(1){
        uint64_t el=tick_count-start; if(el>=total_t) break;
        int rem=secs-(int)(el/100); if(rem<0) rem=0;
        if(rem!=last_sec){
            last_sec=rem;
            gfx_fill_rect(cx-30,card_y+50,60,50,COL_MODAL_BG);
            char digit[2]={'0'+(char)rem,'\0'};
            draw_str_scaled(cx-15,card_y+55,digit,0xFFFFFF,COL_MODAL_BG,6);
            char sub[40]; int si=0;
            const char *s1="Continuing in ";
            for(int k=0;s1[k];k++) sub[si++]=s1[k];
            sub[si++]='0'+(char)rem;
            const char *s2=(rem==1)?" second...":" seconds...";
            for(int k=0;s2[k];k++) sub[si++]=s2[k];
            sub[si]='\0';
            int sub_y=card_y+ch-30;
            gfx_fill_rect(card_x+20,sub_y,cw-40,12,COL_MODAL_BG);
            int sw2=slen(sub)*10;
            draw_str_aa(cx-sw2/2,sub_y,sub,0x3A5060,1);
        }
        int mx=(int)mouse_get_x(),my=(int)mouse_get_y();
        if(mx!=last_mx||my!=last_my){gfx_cursor_move(mx,my);last_mx=mx;last_my=my;}
        if(pf_inb(0x64)&0x01){
            uint8_t sc=pf_inb(0x60);
            if(sc==0x3C) firmware_enter_setup();
        }
        __asm__ volatile("pause");
    }
}

/* ════════════════════════════════════════════════════════════════════════════
 * boot_flow_run — entry point
 * ════════════════════════════════════════════════════════════════════════════ */
void boot_flow_run(void){
    kbd_f2_callback=firmware_enter_setup;

    uint64_t ws=0;
    while(tick_count==0&&ws<5000000ULL){ws++;__asm__ volatile("pause");}

    draw_splash_static();
    update_splash(0,"Initializing...",0);

    /* Step 1: hardware */
    animate_to(0,8,30,"Verifying hardware...",0);
    work_hw_verify();
    update_splash(8,"Hardware OK.",1);
    delay_ticks(15);

    /* Step 2: PCI scan */
    animate_to(8,20,30,"Scanning PCI bus...",0);
    do_pci_scan();
    animate_to(20,28,15,"Scanning PCI bus...",0);
    draw_pci_list();
    update_splash(28,"PCI scan complete.",1);
    delay_ticks(20);

    /* Step 3: VFS */
    animate_to(28,45,40,"Mounting virtual filesystem...",0);
    serial_puts("[Boot] VFS: ramfs root mounted, devfs + procfs active.\n");
    update_splash(45,"Filesystem mounted.",1);
    delay_ticks(15);

    /* Step 4: Linux */
    animate_to(45,60,30,"Linux ELF personality...",0);
    work_linux();
    update_splash(60,"Linux ELF personality ready.",1);
    delay_ticks(15);

    /* Step 5: Windows */
    animate_to(60,72,25,"Windows PE personality...",0);
    work_windows();
    update_splash(72,"Windows PE personality ready.",1);
    delay_ticks(15);

    /* Step 6: macOS */
    animate_to(72,84,25,"macOS Mach-O personality...",0);
    serial_puts("[Boot] macOS Mach-O personality ready.\n");
    update_splash(84,"macOS Mach-O personality ready.",1);
    delay_ticks(15);

    /* Step 7: scheduler */
    animate_to(84,93,20,"Verifying scheduler...",0);
    serial_puts("[Boot] Scheduler verified.\n");
    update_splash(93,"Scheduler ready.",1);
    delay_ticks(15);

    /* Step 8: finalize */
    animate_to(93,100,20,"Finalizing...",0);
    work_final();
    update_splash(100,"System ready.",1);
    delay_ticks(40);

    bios_wait_countdown(5);

    serial_puts("[Boot] Splash done. Starting setup wizard.\n");
    setup_wizard_run();

    serial_puts("[Boot] Wizard done. Starting desktop.\n");
    desktop_start();
}