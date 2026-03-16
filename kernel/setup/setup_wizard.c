/*
 * kernel/setup/setup_wizard.c — OcarinaOs First-Run Setup Wizard
 *
 * FULL-SCREEN layout matching the HTML prototype exactly:
 *
 *   ┌────────────────────────────────────────────────────────┐
 *   │  SIDEBAR (200 px)  │  CONTENT AREA (screen_w - 200)   │
 *   │  dark 0x0F172A     │  light 0xF0F4F8                   │
 *   │                    │                                   │
 *   │  Logo              │  Page title + accent bar          │
 *   │  Step list         │  Page body                        │
 *   │  (done/active/pend)│                                   │
 *   │                    │  FOOTER: dots · Back · Continue   │
 *   ├────────────────────┴───────────────────────────────────┤
 *   │  TASKBAR  (48 px dark strip)  clock · wifi · bt · kbd  │
 *   └────────────────────────────────────────────────────────┘
 *
 * All colours from the HTML CSS variables.
 * Accent colour updated to match HTML: #0EA5E9 (sky-500) / #6366F1 (indigo).
 * Text is rendered through font_atlas.  No external image assets needed.
 * Mouse and keyboard are fully live during the wizard.
 */

#include "setup_wizard.h"
#include "../i18n/locale.h"
#include "storage/ata.h"
#include "../../include/ocarina_cfg.h"
#include "../gui/taskbar.h"
#include "display/fb.h"
#include "display/gfx.h"
#include "display/font_atlas.h"
#include "platform/serial.h"
#include "input/kbd.h"
#include "input/kbd_layout.h"
#include "input/mouse.h"
#include "audio/sound.h"
#include "../gui/compositor.h"
#include "../gui/surface.h"
#include "assets/icons/tray_icons.h"   /* pre-rasterized Material Design icon masks */
/* Forward-declare user_config_t so taskbar.h can reference it. */
struct user_config;
typedef struct user_config user_config_t;
#include "../gui/taskbar.h"
#include <stdint.h>
#include <stddef.h>

/* ═══════════════════════════════════════════════════════════════════════════
 * Palette  — HTML CSS variables
 * ═══════════════════════════════════════════════════════════════════════════ */
/* Sidebar */
#define C_SB_BG         0x0F172A
#define C_SB_ACTIVE_BG  0x142340   /* rgba(14,165,233,.10) on dark */
#define C_SB_DIVIDER    0x1E293B
#define C_SB_BRAND      0xE2E8F0
#define C_SB_TAG        0x334155
#define C_SB_LBL_ACT    0xE2E8F0
#define C_SB_LBL_DONE   0x475569
#define C_SB_LBL_PEND   0x334155
#define C_SB_NUM_PEND   0x1E293B   /* circle bg for pending */
#define C_SB_VER        0x1E293B

/* Content / panel */
#define C_BG            0xF0F4F8   /* --bg */
#define C_PANEL         0xFFFFFF   /* --panel / --card */
#define C_INPUT_BG      0xF8FAFC
#define C_BORDER        0xE2E8F0
#define C_BORDER_FOCUS  0x0EA5E9

/* Accent: sky-500 → indigo gradient; we use the start colour for solids */
#define C_ACCENT        0x0EA5E9
#define C_ACCENT2       0x6366F1
#define C_ACCENT_GLOW   0xD0EDFB   /* rgba(14,165,233,.25) approx */

/* Text */
#define C_T1            0x0F172A
#define C_T2            0x475569
#define C_T3            0x94A3B8

/* Semantic */
#define C_OK            0x10B981
#define C_OK_BG         0xD1FAE5
#define C_ERR           0xF43F5E
#define C_WARN          0xF59E0B

/* Buttons */
#define C_BTN_FG        0xFFFFFF
#define C_BTN_SEC_BG    0xF8FAFC
#define C_BTN_SEC_FG    0x475569
#define C_BTN_SEC_BDR   0xE2E8F0
#define C_BTN_SEC_HOV   0xF1F5F9

/* Taskbar */
#define C_TB_BG         0x0D1117
#define C_TB_ICON       0x334155
#define C_TB_ICON_HOV   0x94A3B8
#define C_TB_ICON_ON    0x38BDF8
#define C_TB_TIME       0x94A3B8
#define C_TB_DATE       0x1E293B
#define C_TB_DIV        0x1A2030

/* Card selected */
#define C_CARD_SEL_BG   0xEFF8FF
#define C_CARD_SEL_BDR  0x0EA5E9

/* Vol */
#define C_VOL_TRACK     0xE2E8F0
#define C_VOL_FILL      0x0EA5E9
#define C_VOL_MUTE      0xF43F5E

/* ═══════════════════════════════════════════════════════════════════════════
 * Layout  — all derived from screen size at run-time
 * ═══════════════════════════════════════════════════════════════════════════ */
#define SIDEBAR_W   200
#define TB_H         48          /* taskbar height */
#define FOOTER_H     52          /* footer strip inside content */
#define R_BTN         9
#define R_CARD       14
#define R_CARD_SM     9
#define R_INP         9
#define R_BADGE       5
#define BTN_H        40
#define BTN_NEXT_W  160
#define BTN_BACK_W  100
#define NUM_PAGES     8
#define SB_STEP_H    40          /* height of each sidebar step row */
#define SB_STEP_FIRST_Y  82     /* y of first step row (rel to screen top) */

static int g_sw, g_sh;          /* screen size */

/* Full-screen off-screen surface — compositor blends it at z=50 */
static surface_t *g_wz_surface = NULL;

static inline void wz_push(void) {
    if (g_wz_surface)
        gfx_push_target(g_wz_surface->pixels,
                        g_wz_surface->x, g_wz_surface->y,
                        g_wz_surface->w, g_wz_surface->h);
}
static inline void wz_pop(void) {
    if (g_wz_surface) { gfx_pop_target(); surface_mark_dirty(g_wz_surface); }
}

/* ─── Current active wizard page (tracked so repaint callback knows what to redraw) ─── */
static int g_current_page = 0;

/* Derived geometry — recomputed in setup_wizard_run() */
static int g_cont_x;            /* content area left edge */
static int g_cont_y;            /* content area top  = 0 */
static int g_cont_w;            /* screen_w - SIDEBAR_W */
static int g_cont_h;            /* screen_h - TB_H - FOOTER_H */
static int g_foot_y;            /* footer top */
static int g_tb_y;              /* taskbar top */

/* Content padding */
#define PAD          36
#define USE_W        (g_cont_w - PAD*2)

/* Button positions — right-aligned in footer */
#define BTN_NEXT_X   (g_cont_x + g_cont_w - PAD - BTN_NEXT_W)
#define BTN_NEXT_Y   (g_foot_y + (FOOTER_H - BTN_H)/2)
#define BTN_BACK_X   (g_cont_x + PAD)
#define BTN_BACK_Y   BTN_NEXT_Y

/* ═══════════════════════════════════════════════════════════════════════════
 * Wizard config (output)
 * ═══════════════════════════════════════════════════════════════════════════ */
wz_config_t g_wz_config = {
    .username   = "",
    .language   = "en",
    .kbd_layout = "us",
    .year=2026,.month=3,.day=14,
    .hour=12,  .minute=0,
    .sound_vol=75,.sound_mute=0,.sound_skip=0,
    .disk_idx=-1,.part_idx=-1,.format_disk=0,
    .completed=0,
};

/* ═══════════════════════════════════════════════════════════════════════════
 * String helpers  (no libc)
 * ═══════════════════════════════════════════════════════════════════════════ */
static int   wz_slen(const char *s){int n=0;while(s[n])n++;return n;}
static void  wz_scopy(char *d,const char *s,int max){int i=0;while(i<max-1&&s[i]){d[i]=s[i];i++;}d[i]=0;}
static int   wz_streq(const char *a,const char *b){while(*a&&*b){if(*a!=*b)return 0;a++;b++;}return *a==*b;}
static void  wz_itoa(int v,char *buf){if(!v){buf[0]='0';buf[1]=0;return;}int i=0;char t[12];while(v){t[i++]='0'+v%10;v/=10;}for(int k=i-1;k>=0;k--)buf[i-1-k]=t[k];buf[i]=0;}
static void  wz_itoa2(int v,char *buf){buf[0]='0'+(v/10)%10;buf[1]='0'+v%10;buf[2]=0;}
static void  wz_strcat(char *d,const char *s){int n=wz_slen(d);wz_scopy(d+n,s,128-n);}

/* ═══════════════════════════════════════════════════════════════════════════
 * Font atlas wrappers
 * ═══════════════════════════════════════════════════════════════════════════ */
static int  wz_text (int x,int y,const char *s,uint32_t fg,uint32_t bg,int sz){return font_atlas_draw_str(x,y,s,fg,bg,sz);}
static void wz_textc(int cx,int y,const char *s,uint32_t fg,uint32_t bg,int sz){int w=font_atlas_str_w(s,sz);font_atlas_draw_str(cx-w/2,y,s,fg,bg,sz);}
/* wz_textr: right-aligned text helper — kept for future use */
static void wz_textr(int rx,int y,const char *s,uint32_t fg,uint32_t bg,int sz) __attribute__((unused));
static void wz_textr(int rx,int y,const char *s,uint32_t fg,uint32_t bg,int sz){int w=font_atlas_str_w(s,sz);font_atlas_draw_str(rx-w,y,s,fg,bg,sz);}
static int  wz_strw (const char *s,int sz){return font_atlas_str_w(s,sz);}
static int  wz_glyphh(int sz){return font_atlas_glyph_h(sz);}

/* ── Icon draw helper ───────────────────────────────────────────────────── */
/*
 * wz_icon_draw — blit a TRAY_ICON_SIZE×TRAY_ICON_SIZE alpha mask at (x,y).
 * fg = tint colour.  bg = background (or 0xFF000000 to alpha-blend).
 */
static void wz_icon_draw(int x, int y, const uint8_t *mask,
                          uint32_t fg, uint32_t bg)
{
    if(!mask) return;
    /* Write to active render target — respects the surface system so icon
     * pixels land in the wizard surface buffer (not the raw framebuffer). */
    uint32_t *buf    = gfx_rt_pixels();
    int        stride = gfx_rt_stride();
    int        ox     = gfx_rt_ox();
    int        oy     = gfx_rt_oy();
    int        bw     = gfx_rt_w();
    int        bh     = gfx_rt_h();
    int transp=(bg==0xFF000000u);
    int fg_r=(int)((fg>>16)&0xFF), fg_g=(int)((fg>>8)&0xFF), fg_b=(int)(fg&0xFF);
    int bg_r=(int)((bg>>16)&0xFF), bg_g=(int)((bg>>8)&0xFF), bg_b=(int)(bg&0xFF);
    for(int row=0;row<TRAY_ICON_SIZE;row++){
        int py=y+row; int ly=py-oy;
        if(ly<0||ly>=bh) continue;
        for(int col=0;col<TRAY_ICON_SIZE;col++){
            int px=x+col; int lx=px-ox;
            if(lx<0||lx>=bw) continue;
            uint32_t a=mask[row*TRAY_ICON_SIZE+col];
            if(a==0){if(!transp)buf[ly*stride+lx]=0xFF000000u|bg;continue;}
            if(a>=254){buf[ly*stride+lx]=0xFF000000u|fg;continue;}
            int dr,dg2,db2;
            if(transp){uint32_t d=buf[ly*stride+lx];dr=(d>>16)&0xFF;dg2=(d>>8)&0xFF;db2=d&0xFF;}
            else{dr=bg_r;dg2=bg_g;db2=bg_b;}
            buf[ly*stride+lx]=0xFF000000u|(uint32_t)(
                ((fg_r*(int)a+dr *(255-(int)a))>>8)<<16|
                ((fg_g*(int)a+dg2*(255-(int)a))>>8)<<8 |
                ((fg_b*(int)a+db2*(255-(int)a))>>8));
        }
    }
}
/* Centred icon helper */
static void wz_icon_at(int cx,int cy,const uint8_t *mask,uint32_t fg,uint32_t bg){
    wz_icon_draw(cx-TRAY_ICON_SIZE/2, cy-TRAY_ICON_SIZE/2, mask, fg, bg);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Hit-test
 * ═══════════════════════════════════════════════════════════════════════════ */
typedef struct{int x,y,w,h;}rect_t;
static int hit(const rect_t *r,int mx,int my){return mx>=r->x&&mx<r->x+r->w&&my>=r->y&&my<r->y+r->h;}

/* ═══════════════════════════════════════════════════════════════════════════
 * Gradient fill helper  (horizontal left→right two-colour)
 * ═══════════════════════════════════════════════════════════════════════════ */
static void grad_h(int x,int y,int w,int h,uint32_t c0,uint32_t c1){
    int r0=(c0>>16)&0xFF,g0=(c0>>8)&0xFF,b0=c0&0xFF;
    int r1=(c1>>16)&0xFF,g1=(c1>>8)&0xFF,b1=c1&0xFF;
    for(int i=0;i<w;i++){
        uint32_t c=(uint32_t)(((r0+(r1-r0)*i/(w-1))<<16)|
                              ((g0+(g1-g0)*i/(w-1))<<8)|
                               (b0+(b1-b0)*i/(w-1)));
        gfx_fill_rect(x+i,y,1,h,c);
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Button
 * ═══════════════════════════════════════════════════════════════════════════ */
typedef struct{rect_t r;const char *label;int primary;}btn_t;

static void btn_draw(const btn_t *b,int hov){
    if(b->primary){
        /* gradient fill: accent → accent2 */
        uint32_t c0=hov?0x0284C7:C_ACCENT;
        uint32_t c1=hov?0x4F46E5:C_ACCENT2;
        grad_h(b->r.x,b->r.y,b->r.w,b->r.h,c0,c1);
        /* round corners by filling corners with parent bg */
        int rr=R_BTN;
        gfx_fill_rect(b->r.x,b->r.y,rr,rr,C_PANEL);
        gfx_fill_rect(b->r.x+b->r.w-rr,b->r.y,rr,rr,C_PANEL);
        gfx_fill_rect(b->r.x,b->r.y+b->r.h-rr,rr,rr,C_PANEL);
        gfx_fill_rect(b->r.x+b->r.w-rr,b->r.y+b->r.h-rr,rr,rr,C_PANEL);
        gfx_fill_rect_rounded(b->r.x,b->r.y,b->r.w,b->r.h,R_BTN,0);
        /* redo with gradient clipped to rounded rect — approximate with rect */
        grad_h(b->r.x+rr,b->r.y,b->r.w-rr*2,b->r.h,c0,c1);
        gfx_fill_rect(b->r.x,b->r.y+rr,rr,b->r.h-rr*2,c0);
        gfx_fill_rect(b->r.x+b->r.w-rr,b->r.y+rr,rr,b->r.h-rr*2,c1);
        /* corners (filled arc approx) */
        gfx_fill_rect_rounded(b->r.x,b->r.y,b->r.w,b->r.h,R_BTN,c0);
        grad_h(b->r.x,b->r.y,b->r.w,b->r.h,c0,c1);
    } else {
        uint32_t bg=hov?C_BTN_SEC_HOV:C_BTN_SEC_BG;
        gfx_fill_rect_rounded(b->r.x,b->r.y,b->r.w,b->r.h,R_BTN,bg);
        gfx_draw_rect_rounded(b->r.x,b->r.y,b->r.w,b->r.h,R_BTN,C_BTN_SEC_BDR);
    }
    uint32_t fg=b->primary?C_BTN_FG:C_BTN_SEC_FG;
    int gh=wz_glyphh(13);
    wz_textc(b->r.x+b->r.w/2,b->r.y+(b->r.h-gh)/2,b->label,fg,
             b->primary?0xFF000000u:C_BTN_SEC_BG,13);
}
static int btn_hov(const btn_t *b,int mx,int my){return hit(&b->r,mx,my);}

/* ═══════════════════════════════════════════════════════════════════════════
 * Input field
 * ═══════════════════════════════════════════════════════════════════════════ */
typedef struct{
    rect_t r;
    char buf[128];int len;
    int focused,password;
    const char *placeholder;
}inp_t;

static void inp_draw(const inp_t *f){
    uint32_t bdr=f->focused?C_BORDER_FOCUS:C_BORDER;
    uint32_t bg =f->focused?C_PANEL:C_INPUT_BG;
    gfx_fill_rect_rounded(f->r.x,f->r.y,f->r.w,f->r.h,R_INP,bg);
    gfx_draw_rect_rounded(f->r.x,f->r.y,f->r.w,f->r.h,R_INP,bdr);
    if(f->focused)
        gfx_draw_rect_rounded(f->r.x-1,f->r.y-1,f->r.w+2,f->r.h+2,R_INP+1,C_ACCENT_GLOW);
    int tx=f->r.x+14,ty=f->r.y+(f->r.h-wz_glyphh(14))/2;
    if(f->len==0&&!f->focused){
        wz_text(tx,ty,f->placeholder,C_T3,bg,14);
    } else if(f->password){
        int gap=10;
        for(int i=0;i<f->len;i++)
            gfx_fill_ellipse(tx+i*gap+4,ty+wz_glyphh(14)/2,3,3,C_T1);
        if(f->focused)
            gfx_fill_rect(tx+f->len*gap,ty-1,2,wz_glyphh(14)+2,C_ACCENT);
    } else {
        wz_text(tx,ty,f->buf,C_T1,bg,14);
        if(f->focused){
            int cw=wz_strw(f->buf,14);
            gfx_fill_rect(tx+cw+1,ty-1,2,wz_glyphh(14)+2,C_ACCENT);
        }
    }
}
static void inp_feed(inp_t *f,int c){
    if(c==0x08||c==0x7F){if(f->len>0){f->len--;f->buf[f->len]=0;}}
    else if(c>=0x20&&c<0x7F&&f->len<127){f->buf[f->len++]=(char)c;f->buf[f->len]=0;}
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Volume slider
 * ═══════════════════════════════════════════════════════════════════════════ */
static void draw_vol_bar(int x,int y,int w,int vol,int muted){
    int h=4;
    uint32_t fill=muted?C_VOL_MUTE:C_VOL_FILL;
    gfx_fill_rect_rounded(x,y,w,h,2,C_VOL_TRACK);
    int fw=vol*w/100;
    if(fw>0) gfx_fill_rect_rounded(x,y,fw,h,2,fill);
    /* thumb */
    int tx2=x+fw; if(tx2>x+w-4)tx2=x+w-4;
    gfx_fill_ellipse(tx2,y+h/2,8,8,C_PANEL);
    gfx_draw_ellipse(tx2,y+h/2,8,8,fill);
    gfx_fill_ellipse(tx2,y+h/2,4,4,fill);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Sidebar step names
 * ═══════════════════════════════════════════════════════════════════════════ */
static const char *g_step_labels[NUM_PAGES]={
    "Welcome","Language","Account","Keyboard","Date & Time","Sound","Disk","Done"
};

/* ═══════════════════════════════════════════════════════════════════════════
 * SIDEBAR
 * ═══════════════════════════════════════════════════════════════════════════ */
static void draw_sidebar(int page){
    /* full sidebar background */
    gfx_fill_rect(0,0,SIDEBAR_W,g_sh-TB_H,C_SB_BG);

    /* logo area top */
    int lh=70;
    gfx_fill_rect(0,0,SIDEBAR_W,lh,0x080E1A);

    /* logo icon square — 30×30, radius 7, gradient accent→accent2 columns */
    /* The logo area bg (0x080E1A) is already drawn, so corner pixels are correct. */
    int ico_x=14,ico_y=13,ico_s=30,ico_r=7;
    {
        int ra=(C_ACCENT>>16)&0xFF, ga=(C_ACCENT>>8)&0xFF, ba=C_ACCENT&0xFF;
        int rb=(C_ACCENT2>>16)&0xFF, gb=(C_ACCENT2>>8)&0xFF, bb=C_ACCENT2&0xFF;
        /* draw every pixel inside the rounded rect with its gradient colour */
        for(int col=0;col<ico_s;col++){
            int t=col*255/(ico_s-1);
            uint32_t cc=(uint32_t)(((ra*(255-t)+rb*t)/255)<<16|
                                   ((ga*(255-t)+gb*t)/255)<<8 |
                                    (ba*(255-t)+bb*t)/255);
            /* vertical span for this column inside rounded rect */
            int y0=0, y1=ico_s-1;
            if(col<ico_r){
                int dx=ico_r-col-1;
                int dy=(int)(ico_r-1);
                while(dy>=0&&dx*dx+(dy-ico_r+1)*(dy-ico_r+1)>ico_r*ico_r) dy--;
                y0=ico_r-1-dy;
            } else if(col>=ico_s-ico_r){
                int dx=col-(ico_s-ico_r);
                int dy=ico_r-1;
                while(dy>=0&&dx*dx+(dy-ico_r+1)*(dy-ico_r+1)>ico_r*ico_r) dy--;
                y0=ico_r-1-dy;
            }
            y1=ico_s-1-y0;
            for(int row=y0;row<=y1;row++)
                gfx_put_pixel(ico_x+col,ico_y+row,cc);
        }
    }
    /* white "O" centred in icon — use C_ACCENT as bg so it doesn't render black */
    wz_textc(ico_x+ico_s/2,ico_y+(ico_s-wz_glyphh(13))/2,
             "O",0xFFFFFF,C_ACCENT,13);
    /* brand text to the right of icon */
    wz_text(ico_x+ico_s+9,ico_y+4,"OcarinaOs",C_SB_BRAND,0x080E1A,13);
    wz_text(ico_x+ico_s+9,ico_y+21,"Setup Wizard",0x334155,0x080E1A,10);

    /* divider */
    gfx_fill_rect(0,lh,SIDEBAR_W,1,C_SB_DIVIDER);

    /* steps */
    int sy=SB_STEP_FIRST_Y;
    for(int i=0;i<NUM_PAGES;i++){
        int act =(i==page);
        int done=(i< page);

        /* active row highlight + left accent bar */
        if(act){
            gfx_fill_rect(0,sy,SIDEBAR_W,SB_STEP_H,C_SB_ACTIVE_BG);
            /* gradient accent bar 3px */
            for(int row=0;row<SB_STEP_H;row++){
                int t=row*255/(SB_STEP_H-1);
                uint32_t c=(uint32_t)(
                    ((C_ACCENT>>16&0xFF)*(255-t)/255+(C_ACCENT2>>16&0xFF)*t/255)<<16|
                    ((C_ACCENT>>8 &0xFF)*(255-t)/255+(C_ACCENT2>>8 &0xFF)*t/255)<<8 |
                    ((C_ACCENT    &0xFF)*(255-t)/255+(C_ACCENT2    &0xFF)*t/255));
                gfx_fill_rect(0,sy+row,3,1,c);
            }
        }

        /* number circle — 12px radius */
        int cx2=22, cy2=sy+SB_STEP_H/2;
        uint32_t nbg = act  ? C_ACCENT
                     : done ? 0x052E16
                            : C_SB_NUM_PEND;
        uint32_t nfg = (act||done) ? C_BTN_FG : C_SB_LBL_PEND;
        gfx_fill_ellipse(cx2,cy2,12,12,nbg);

        if(done){
            /* checkmark */
            for(int k=0;k<4;k++) gfx_fill_rect(cx2-5+k,cy2+k-2,1,2,nfg);
            for(int k=0;k<6;k++) gfx_fill_rect(cx2-2+k,cy2  -k,1,2,nfg);
        } else {
            char nb[3]; nb[0]='0'+i+1; nb[1]=0;
            wz_textc(cx2,cy2-wz_glyphh(11)/2,nb,nfg,nbg,11);
        }

        /* label */
        uint32_t lc  = act?C_SB_LBL_ACT : done?C_SB_LBL_DONE : C_SB_LBL_PEND;
        uint32_t lbg = act?C_SB_ACTIVE_BG : C_SB_BG;
        wz_text(42, sy+(SB_STEP_H-wz_glyphh(13))/2, g_step_labels[i], lc, lbg, 13);

        sy+=SB_STEP_H;
    }

    /* bottom accent glow: HTML sidebar::after gradient */
    for(int row=0;row<80;row++){
        int alpha=row*10/80;  /* 0..10 opacity */
        uint32_t blend=(uint32_t)(((0x0E*alpha)/10)<<16|(( 0xA5*alpha)/10)<<8|((0xE9*alpha)/10));
        /* blend over sidebar bg */
        gfx_fill_rect(0,g_sh-TB_H-80+row,SIDEBAR_W,1,
            (uint32_t)(0x0F172A)|((blend)&0x0F0F0F));
    }
    /* version tag at bottom of sidebar */
    wz_text(14,g_sh-TB_H-18,"OcarinaOs v0.15",C_SB_VER,C_SB_BG,11);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * FOOTER  (progress dots + Back/Continue buttons)
 * ═══════════════════════════════════════════════════════════════════════════ */
static void draw_footer_dots(int page){
    /* HTML: active dot = 20px wide pill gradient, done = 5px green, pending = 5px #E2E8F0 */
    /* Calculate total width: active(20) + 5*(NUM_PAGES-1) + gaps */
    int active_w=20, dot_w=5, gap=5;
    int total=active_w + (NUM_PAGES-1)*dot_w + NUM_PAGES*gap;
    int dx=g_cont_x+(g_cont_w-total)/2;
    int dy=g_foot_y+FOOTER_H/2-2;   /* vertically centered, 5px tall */
    for(int i=0;i<NUM_PAGES;i++){
        if(i==page){
            /* active: gradient pill 20x5 */
            for(int px=0;px<active_w;px++){
                int r=(int)((0x0E*(active_w-px)+0x63*px)/active_w);
                int g2=(int)((0xA5*(active_w-px)+0x66*px)/active_w);
                int b=(int)((0xE9*(active_w-px)+0xF1*px)/active_w);
                gfx_fill_rect(dx+px,dy,1,5,(uint32_t)(r<<16|g2<<8|b));
            }
            dx+=active_w+gap;
        } else if(i<page){
            /* done: green dot */
            gfx_fill_rect_rounded(dx,dy,dot_w,5,2,C_OK);
            dx+=dot_w+gap;
        } else {
            /* pending: border color */
            gfx_fill_rect_rounded(dx,dy,dot_w,5,2,C_BORDER);
            dx+=dot_w+gap;
        }
    }
}

static void draw_footer(int page,const btn_t *back,const btn_t *next,int hb,int hn){
    gfx_fill_rect(g_cont_x,g_foot_y,g_cont_w,FOOTER_H,C_PANEL);
    gfx_fill_rect(g_cont_x,g_foot_y,g_cont_w,1,C_BORDER);
    draw_footer_dots(page);
    if(page>0) btn_draw(back,hb);
    btn_draw(next,hn);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * TASKBAR
 * ═══════════════════════════════════════════════════════════════════════════ */
static void draw_taskbar(void){
    gfx_fill_rect(0,g_tb_y,g_sw,TB_H,C_TB_BG);
    gfx_fill_rect(0,g_tb_y,g_sw,1,C_TB_DIV);

    /* clock — right side */
    /* taskbar_tick() handles the live clock; we just call taskbar_draw() */
    taskbar_draw();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Page header (title + accent bar + subtitle)
 * ═══════════════════════════════════════════════════════════════════════════ */
static void draw_page_header(const char *title,const char *sub){
    int ty=g_cont_y+32;
    wz_text(g_cont_x+PAD,ty,title,C_T1,C_PANEL,22);
    /* accent bar: 36px wide, 4px tall, gradient sky→indigo */
    int bx=g_cont_x+PAD, by=ty+wz_glyphh(22)+10;
    for(int i=0;i<36;i++){
        int r2=(int)((0x0E*(36-i)+0x63*i)/36);
        int g2=(int)((0xA5*(36-i)+0x66*i)/36);
        int b2=(int)((0xE9*(36-i)+0xF1*i)/36);
        gfx_fill_rect(bx+i,by,1,4,(uint32_t)(r2<<16|g2<<8|b2));
    }
    if(sub) wz_text(g_cont_x+PAD,by+4+8,sub,C_T2,C_PANEL,13);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Full chrome redraw
 * ═══════════════════════════════════════════════════════════════════════════ */
static void draw_chrome(int page,const btn_t *back,const btn_t *next,int hb,int hn){
    /* content background */
    gfx_fill_rect(g_cont_x,0,g_cont_w,g_sh-TB_H,C_PANEL);
    /* sidebar | content divider */
    gfx_fill_rect(SIDEBAR_W,0,1,g_sh-TB_H,C_BORDER);

    draw_sidebar(page);
    draw_footer(page,back,next,hb,hn);
    draw_taskbar();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Spin-wait (lets IRQs fire so mouse/kbd stay live)
 * ═══════════════════════════════════════════════════════════════════════════ */
static void wz_pause(void){
    /* Only mark the wizard surface dirty if something was actually drawn to
     * it since the last flush.  gfx_rt_take_dirty() checks the current RT
     * stack level (wizard = level 0) without being confused by taskbar draws
     * which happen at level 1 (tb_push/tb_pop on top of the wizard RT). */
    if (g_wz_surface && gfx_rt_take_dirty())
        surface_mark_dirty(g_wz_surface);
    compositor_flush();             /* push frame to GPU if VirtIO active */
    __asm__ volatile("sti; hlt");   /* sleep until next IRQ (PIT/PS2) */
}

/* ═══════════════════════════════════════════════════════════════════════════
 * PAGE 0 — Welcome
 * ═══════════════════════════════════════════════════════════════════════════ */
static int page_welcome(void){
    btn_t bnext={{BTN_NEXT_X,BTN_NEXT_Y,BTN_NEXT_W,BTN_H},"Continue >",1};
    int hn=0,prev_btn=(int)(mouse_get_buttons()&1);

    /* Drain any stale keypresses from previous page */
    while(kbd_poll()!=-1){}

    /* content — ly calculated from actual rendered heights */
    int lx=g_cont_x+PAD;
    int ly=g_cont_y+32+wz_glyphh(22)+10+4+8+wz_glyphh(13)+20;
    gfx_fill_rect(g_cont_x,g_cont_y,g_cont_w,g_cont_h,C_PANEL);
    draw_page_header("Welcome to OcarinaOs",
                     "Let's set up your system in a few simple steps.");
    int gh14=wz_glyphh(14);

    static const char *items[]={
        "Create a user account",
        "Select keyboard layout",
        "Set date and time",
        "Configure audio",
    };
    for(int i=0;i<4;i++){
        /* gradient bullet dot */
        int by2=ly+gh14/2;
        gfx_fill_ellipse(lx+5,by2,5,5,C_ACCENT);
        gfx_fill_ellipse(lx+5,by2,2,2,C_ACCENT2);
        wz_text(lx+16,ly,items[i],C_T2,C_PANEL,14);
        ly+=gh14+12;
    }

    /* info card */
    ly+=16;
    int cw=USE_W;
    int line_h=wz_glyphh(12);
    int ch=line_h*3+32;
    gfx_fill_rect_rounded(lx,ly,cw,ch,R_CARD_SM,0xEFF8FE);
    gfx_draw_rect_rounded(lx,ly,cw,ch,R_CARD_SM,0xB3DFF7);
    gfx_fill_rect_rounded(lx,ly,3,ch,R_CARD_SM,C_ACCENT);  /* left accent stripe */
    int ity=ly+12;
    /* wifi atlas icon */
    wz_icon_at(lx+22, ity+line_h/2, icon_wifi, C_ACCENT, 0xFF000000u);
    wz_text(lx+38,ity,"Wi-Fi  |  Bluetooth  |  LAN  available in the tray",
            C_ACCENT,0xEFF8FE,12);
    wz_text(lx+14,ity+line_h+5,
            "Click the tray icons at the bottom of the screen to change",
            C_T2,0xEFF8FE,12);
    wz_text(lx+14,ity+line_h*2+8,
            "network and audio settings at any time.",
            C_T2,0xEFF8FE,12);

    btn_draw(&bnext,0);

    for(;;){
        int mx=mouse_get_x(),my=mouse_get_y();
        int cur_btn=(int)(mouse_get_buttons()&1);
        int clicked=cur_btn&&!prev_btn; prev_btn=cur_btn;
        mx=mouse_get_x(); my=mouse_get_y();
        /* Nav buttons take priority — close any open popup first */
        if(clicked&&btn_hov(&bnext,mx,my)){taskbar_close_popup();return 1;}
        taskbar_handle_mouse(mx, my, (uint8_t)mouse_get_buttons());
        int nhn=btn_hov(&bnext,mx,my);
        if(nhn!=hn){hn=nhn;btn_draw(&bnext,hn);}
        int c=kbd_poll();
        if(c!=-1){ taskbar_handle_key(c); if(c=='\r'||c=='\n'){taskbar_close_popup();return 1;} }
        taskbar_tick();
        wz_pause();
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * PAGE 1 — Language
 * ═══════════════════════════════════════════════════════════════════════════ */
static const struct{const char *code,*native,*english,*kbd;}g_langs[15]={
    {"en","English",    "English (US)",    "us"},
    {"hu","Magyar",     "Hungarian",       "hu"},
    {"de","Deutsch",    "German",          "de"},
    {"fr","Francais",   "French",          "fr"},
    {"es","Espanol",    "Spanish",         "us"},
    {"it","Italiano",   "Italian",         "us"},
    {"pt","Portugues",  "Portuguese",      "us"},
    {"pl","Polski",     "Polish",          "de"},
    {"nl","Nederlands", "Dutch",           "us"},
    {"sv","Svenska",    "Swedish",         "us"},
    {"cs","Cestina",    "Czech",           "de"},
    {"ro","Romana",     "Romanian",        "us"},
    {"tr","Turkce",     "Turkish",         "us"},
    {"fi","Suomi",      "Finnish",         "us"},
    {"no","Norsk",      "Norwegian",       "us"},
};
#define LANG_COUNT_WZ 15

static int page_language(void){
    btn_t bnext={{BTN_NEXT_X,BTN_NEXT_Y,BTN_NEXT_W,BTN_H},"Continue >",1};
    btn_t bback={{BTN_BACK_X,BTN_BACK_Y,BTN_BACK_W,BTN_H},"< Back",0};
    int hn=0,hb=0,prev_btn=(int)(mouse_get_buttons()&1);
    while(kbd_poll()!=-1){}

    int sel=0;
    for(int i=0;i<LANG_COUNT_WZ;i++) if(wz_streq(g_wz_config.language,g_langs[i].code)){sel=i;break;}

    /* 3-column grid, 5 rows for 15 languages */
    int cols=3, gap2=10, ch2=78;
    int cw2=(USE_W - (cols-1)*gap2) / cols;
    int grid_x=g_cont_x+PAD, grid_y=g_cont_y+88;

    void draw_lang_card(int i,int s){
        int col=i%cols, row=i/cols;
        int cx2=grid_x+col*(cw2+gap2);
        int cy2=grid_y+row*(ch2+10);
        uint32_t bg =s?C_CARD_SEL_BG:C_INPUT_BG;
        uint32_t bdr=s?C_CARD_SEL_BDR:C_BORDER;
        gfx_fill_rect_rounded(cx2,cy2,cw2,ch2,R_CARD,bg);
        gfx_draw_rect_rounded(cx2,cy2,cw2,ch2,R_CARD,bdr);
        if(s){
            grad_h(cx2,cy2+10,4,ch2-20,C_ACCENT,C_ACCENT2);
            gfx_fill_ellipse(cx2+cw2-14,cy2+14,10,10,C_ACCENT);
            for(int k=0;k<3;k++) gfx_fill_rect(cx2+cw2-18+k,cy2+14+k-1,1,2,C_BTN_FG);
            for(int k=0;k<5;k++) gfx_fill_rect(cx2+cw2-15+k,cy2+14+1-k,1,2,C_BTN_FG);
        }
        /* Language code badge */
        int bw2=wz_strw(g_langs[i].code,11)+10;
        uint32_t bbg=s?C_ACCENT:C_BORDER;
        uint32_t bfg=s?C_BTN_FG:C_T2;
        gfx_fill_rect_rounded(cx2+10,cy2+10,bw2,18,R_BADGE,bbg);
        wz_textc(cx2+10+bw2/2,cy2+10+(18-wz_glyphh(11))/2,
                 g_langs[i].code,bfg,bbg,11);
        /* Native and English name */
        int ny=cy2+36;
        wz_text(cx2+10,ny,          g_langs[i].native, C_T1,bg,13);
        wz_text(cx2+10,ny+wz_glyphh(13)+4,
                                    g_langs[i].english,s?C_ACCENT:C_T3,bg,11);
    }

    gfx_fill_rect(g_cont_x,g_cont_y,g_cont_w,g_cont_h,C_PANEL);
    draw_page_header("Language","Choose your preferred display language.");
    for(int i=0;i<LANG_COUNT_WZ;i++) draw_lang_card(i,i==sel);
    btn_draw(&bnext,hn); btn_draw(&bback,hb);

    for(;;){
        int mx=mouse_get_x(),my=mouse_get_y();
        int cur_btn=(int)(mouse_get_buttons()&1);
        int clicked=cur_btn&&!prev_btn; prev_btn=cur_btn;
        mx=mouse_get_x(); my=mouse_get_y();
        /* Nav buttons take priority */
        if(clicked&&btn_hov(&bnext,mx,my)){
            taskbar_close_popup();
            wz_scopy(g_wz_config.language,g_langs[sel].code,16);
            wz_scopy(g_wz_config.kbd_layout,g_langs[sel].kbd,8);
            locale_set_code(g_wz_config.language);
            return 1;
        }
        if(clicked&&btn_hov(&bback,mx,my)){taskbar_close_popup();return 0;}
        taskbar_handle_mouse(mx,my,(uint8_t)mouse_get_buttons());

        int nhn=btn_hov(&bnext,mx,my),nhb=btn_hov(&bback,mx,my);
        if(nhn!=hn||nhb!=hb){hn=nhn;hb=nhb;btn_draw(&bnext,hn);btn_draw(&bback,hb);}

        if(clicked){
            for(int i=0;i<LANG_COUNT_WZ;i++){
                int col=i%cols, row=i/cols;
                int ccx=grid_x+col*(cw2+gap2);
                int ccy=grid_y+row*(ch2+10);
                if(mx>=ccx&&mx<ccx+cw2&&my>=ccy&&my<ccy+ch2){
                    if(sel!=i){int old=sel;sel=i;draw_lang_card(old,0);draw_lang_card(sel,1);}
                    break;
                }
            }
        }
        int c=kbd_poll();
        if(c!=-1){
            taskbar_handle_key(c);
            if(c=='\r'||c=='\n'){
                taskbar_close_popup();
                wz_scopy(g_wz_config.language,g_langs[sel].code,16);
                wz_scopy(g_wz_config.kbd_layout,g_langs[sel].kbd,8);
                locale_set_code(g_wz_config.language);
                return 1;
            }
        }
        taskbar_tick();
        wz_pause();
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * PAGE 2 — Account
 * ═══════════════════════════════════════════════════════════════════════════ */
static int page_account(void){
    btn_t bnext={{BTN_NEXT_X,BTN_NEXT_Y,BTN_NEXT_W,BTN_H},"Continue >",1};
    btn_t bback={{BTN_BACK_X,BTN_BACK_Y,BTN_BACK_W,BTN_H},"< Back",0};
    bnext.label=loc(S_CONTINUE); bback.label=loc(S_BACK);
    int hn=0,hb=0,prev_btn=(int)(mouse_get_buttons()&1);

    /* Drain stale keypresses */
    while(kbd_poll()!=-1){}

    int field_x=g_cont_x+PAD, field_w=USE_W, field_h=44;
    int uy=g_cont_y+130, py2=uy+field_h+36;

    inp_t uname={{field_x,uy,field_w,field_h},"",0,1,0,"pl. alice"};
    inp_t passw={{field_x,py2,field_w,field_h},"",0,0,1,"Leave empty to skip"};
    wz_scopy(uname.buf,g_wz_config.username,64);
    uname.len=wz_slen(uname.buf);

    char errmsg[64]="";

    #define REDRAW_ACCOUNT() do{ \
        gfx_fill_rect(g_cont_x,g_cont_y,g_cont_w,g_cont_h,C_PANEL); \
        draw_page_header(loc(S_WZ_ACCT_TITLE),loc(S_WZ_ACCT_SUB)); \
        wz_text(field_x,uy-18,loc(S_WZ_ACCT_USER),C_T2,C_PANEL,12); \
        inp_draw(&uname); \
        if(errmsg[0]) wz_text(field_x,uy+field_h+6,errmsg,C_ERR,C_PANEL,12); \
        wz_text(field_x,py2-18,loc(S_WZ_ACCT_PASS),C_T2,C_PANEL,12); \
        inp_draw(&passw); \
        btn_draw(&bnext,hn); btn_draw(&bback,hb); \
    }while(0)

    REDRAW_ACCOUNT();

    for(;;){
        int mx=mouse_get_x(),my=mouse_get_y();

        int cur_btn=(int)(mouse_get_buttons()&1);
        int clicked=cur_btn&&!prev_btn; prev_btn=cur_btn;
        mx=mouse_get_x(); my=mouse_get_y();
        /* Nav buttons take priority — close any open popup first */
        if(clicked&&btn_hov(&bnext,mx,my)){
            if(uname.len==0){wz_scopy(errmsg,"Username cannot be empty.",64);REDRAW_ACCOUNT();}
            else{taskbar_close_popup();wz_scopy(g_wz_config.username,uname.buf,64);return 1;}
        }
        if(clicked&&btn_hov(&bback,mx,my)){taskbar_close_popup();return 0;}
        taskbar_handle_mouse(mx, my, (uint8_t)mouse_get_buttons());

        int nhn=btn_hov(&bnext,mx,my),nhb=btn_hov(&bback,mx,my);
        if(nhn!=hn||nhb!=hb){hn=nhn;hb=nhb;btn_draw(&bnext,hn);btn_draw(&bback,hb);}

        if(clicked){
            if(hit(&uname.r,mx,my)){uname.focused=1;passw.focused=0;inp_draw(&uname);inp_draw(&passw);}
            if(hit(&passw.r,mx,my)){passw.focused=1;uname.focused=0;inp_draw(&uname);inp_draw(&passw);}
        }
        int c=kbd_poll();
        if(c!=-1){
            taskbar_handle_key(c);
            if(c=='\r'||c=='\n'){
                if(uname.focused){
                    if(uname.len==0){wz_scopy(errmsg,"Username cannot be empty.",64);REDRAW_ACCOUNT();}
                    else{passw.focused=1;uname.focused=0;inp_draw(&uname);inp_draw(&passw);}
                } else {
                    if(uname.len>0){taskbar_close_popup();wz_scopy(g_wz_config.username,uname.buf,64);return 1;}
                }
            } else if(c=='\t'){
                uname.focused=!uname.focused;passw.focused=!passw.focused;
                inp_draw(&uname);inp_draw(&passw);
            } else {
                if(uname.focused){errmsg[0]=0;inp_feed(&uname,c);inp_draw(&uname);}
                else              {inp_feed(&passw,c);inp_draw(&passw);}
            }
        }
        taskbar_tick();
        wz_pause();
    }
    #undef REDRAW_ACCOUNT
}

/* ═══════════════════════════════════════════════════════════════════════════
 * PAGE 2 — Keyboard layout  (2×2 selection cards)
 * ═══════════════════════════════════════════════════════════════════════════ */
static const struct{const char *id,*name,*sample,*region;}g_kbd_layouts[4]={
    {"us","US QWERTY","@#$%","English (US)"},
    {"hu","HU QWERTZ","ouoo","Hungarian (HU)"},
    {"de","DE QWERTZ","aouz","Deutsch (DE)"},
    {"fr","FR AZERTY","eaee","French (FR)"},
};

static int page_keyboard(void){
    btn_t bnext={{BTN_NEXT_X,BTN_NEXT_Y,BTN_NEXT_W,BTN_H},"Continue >",1};
    btn_t bback={{BTN_BACK_X,BTN_BACK_Y,BTN_BACK_W,BTN_H},"< Back",0};
    bnext.label=loc(S_CONTINUE); bback.label=loc(S_BACK);
    int hn=0,hb=0,prev_btn=(int)(mouse_get_buttons()&1);

    /* Drain stale keypresses */
    while(kbd_poll()!=-1){}

    int sel=0;
    for(int i=0;i<4;i++) if(wz_streq(g_wz_config.kbd_layout,g_kbd_layouts[i].id)){sel=i;break;}

    int cw2=(USE_W-10)/2, ch2=90;
    int grid_x=g_cont_x+PAD, grid_y=g_cont_y+90, gap2=10;

    void draw_kbd_card(int i,int s){
        int cx2=grid_x+(i&1)*(cw2+gap2);
        int cy2=grid_y+(i>>1)*(ch2+12);
        uint32_t bg =s?C_CARD_SEL_BG:C_INPUT_BG;
        uint32_t bdr=s?C_CARD_SEL_BDR:C_BORDER;
        gfx_fill_rect_rounded(cx2,cy2,cw2,ch2,R_CARD,bg);
        gfx_draw_rect_rounded(cx2,cy2,cw2,ch2,R_CARD,bdr);
        if(s){
            /* left accent bar */
            grad_h(cx2,cy2+12,4,ch2-24,C_ACCENT,C_ACCENT2);
            /* check circle top-right */
            gfx_fill_ellipse(cx2+cw2-16,cy2+16,11,11,C_ACCENT);
            for(int k=0;k<3;k++) gfx_fill_rect(cx2+cw2-20+k,cy2+16+k-1,1,2,C_BTN_FG);
            for(int k=0;k<5;k++) gfx_fill_rect(cx2+cw2-17+k,cy2+16+1-k,1,2,C_BTN_FG);
        }
        /* keyboard atlas icon top-left of card */
        uint32_t ic=s?C_ACCENT:C_T3;
        wz_icon_at(cx2+16, cy2+18, icon_kbd, ic, 0xFF000000u);
        int nx=cx2+34, ny=cy2+8;
        wz_text(nx,ny,g_kbd_layouts[i].name,s?C_T1:C_T1,bg,13);
        wz_text(nx,ny+wz_glyphh(13)+5,g_kbd_layouts[i].sample,s?C_ACCENT:C_T2,bg,12);
        wz_text(nx,ny+wz_glyphh(13)+5+wz_glyphh(12)+4,g_kbd_layouts[i].region,C_T3,bg,11);
    }

    gfx_fill_rect(g_cont_x,g_cont_y,g_cont_w,g_cont_h,C_PANEL);
    draw_page_header(loc(S_WZ_KBD_TITLE),loc(S_WZ_KBD_SUB));
    for(int i=0;i<4;i++) draw_kbd_card(i,i==sel);
    btn_draw(&bnext,hn); btn_draw(&bback,hb);

    for(;;){
        int mx=mouse_get_x(),my=mouse_get_y();

        int cur_btn=(int)(mouse_get_buttons()&1);
        int clicked=cur_btn&&!prev_btn; prev_btn=cur_btn;
        mx=mouse_get_x(); my=mouse_get_y();
        /* Nav buttons take priority — close any open popup first */
        if(clicked&&btn_hov(&bnext,mx,my)){
            taskbar_close_popup();
            wz_scopy(g_wz_config.kbd_layout,g_kbd_layouts[sel].id,8);
            kbd_set_layout(g_kbd_layouts[sel].id); return 1;
        }
        if(clicked&&btn_hov(&bback,mx,my)){taskbar_close_popup();return 0;}
        taskbar_handle_mouse(mx, my, (uint8_t)mouse_get_buttons());

        int nhn=btn_hov(&bnext,mx,my),nhb=btn_hov(&bback,mx,my);
        if(nhn!=hn||nhb!=hb){hn=nhn;hb=nhb;btn_draw(&bnext,hn);btn_draw(&bback,hb);}

        if(clicked){
            for(int i=0;i<4;i++){
                int ccx=grid_x+(i&1)*(cw2+gap2);
                int ccy=grid_y+(i>>1)*(ch2+12);
                if(mx>=ccx&&mx<ccx+cw2&&my>=ccy&&my<ccy+ch2){
                    if(sel!=i){int old=sel;sel=i;draw_kbd_card(old,0);draw_kbd_card(sel,1);}
                    break;
                }
            }
        }
        int c=kbd_poll();
        if(c!=-1){ taskbar_handle_key(c);
          if(c=='\r'||c=='\n'){taskbar_close_popup();wz_scopy(g_wz_config.kbd_layout,g_kbd_layouts[sel].id,8);kbd_set_layout(g_kbd_layouts[sel].id);return 1;} }
        taskbar_tick();
        wz_pause();
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * PAGE 3 — Date & Time  (world map + clock panel, Ubuntu-style)
 * ═══════════════════════════════════════════════════════════════════════════ */
#define DT_TZ_COUNT 18
static const struct { const char *region; const char *city; int utc_h; }
g_tzp[DT_TZ_COUNT] = {
    {"Americas","Los Angeles",-8}, {"Americas","Denver",   -7},
    {"Americas","Chicago",   -6}, {"Americas","New York", -5},
    {"Americas","Sao Paulo", -3}, {"Atlantic","Azores",   -1},
    {"Europe",  "London",     0}, {"Europe",  "Paris",     1},
    {"Africa",  "Cairo",      2}, {"Europe",  "Moscow",    3},
    {"Asia",    "Dubai",      4}, {"Asia",    "Karachi",   5},
    {"Asia",    "Dhaka",      6}, {"Asia",    "Bangkok",   7},
    {"Asia",    "Shanghai",   8}, {"Asia",    "Tokyo",     9},
    {"Pacific", "Sydney",    10}, {"Pacific", "Auckland", 12},
};
static const char *g_mnth_s[12]={
    "Jan","Feb","Mar","Apr","May","Jun",
    "Jul","Aug","Sep","Oct","Nov","Dec"
};

static int page_datetime(void){
    btn_t bnext={{BTN_NEXT_X,BTN_NEXT_Y,BTN_NEXT_W,BTN_H},"Continue >",1};
    btn_t bback={{BTN_BACK_X,BTN_BACK_Y,BTN_BACK_W,BTN_H},"< Back",0};
    bnext.label=loc(S_CONTINUE); bback.label=loc(S_BACK);
    int hn=0,hb=0,prev_btn=(int)(mouse_get_buttons()&1);
    while(kbd_poll()!=-1){}

    /* ── State ── */
    int hour=g_wz_config.hour, minute=g_wz_config.minute;
    int day=g_wz_config.day,   month=g_wz_config.month, year=g_wz_config.year;
    int use_24h=1, net_time=0, tz_idx=6;   /* default: London UTC+0 */

    /* ── Layout ── */
    int body_y    = g_cont_y + 78;
    int lp_x      = g_cont_x + PAD;
    int lp_w      = (USE_W * 56) / 100;
    int map_h     = 200;
    int map_y     = body_y;
    int rp_x      = lp_x + lp_w + 20;
    int rp_w      = (g_cont_x + PAD + USE_W) - rp_x;

    /* Right-panel rows */
    int net_y       = body_y;
    int sep_y       = net_y + 44;
    int tlbl_y      = sep_y + 10;
    int tarr_up_y   = tlbl_y + 20;
    int time_y      = tarr_up_y + 26;
    int tarr_dn_y   = time_y + 52;
    int radio_y     = tarr_dn_y + 30;
    int dlbl_y      = radio_y + 42;
    int darr_up_y   = dlbl_y + 20;
    int date_y      = darr_up_y + 26;
    int darr_dn_y   = date_y + 62;

    /* Large time boxes centred in right panel */
    int thw=64, tmw=64, tcolon=26;
    int thx = rp_x + (rp_w - thw - tcolon - tmw) / 2;
    int tmx = thx + thw + tcolon;

    /* Date spinner boxes centred in right panel */
    int ddw=50, dmonw=80, dyw=68, dgap=10;
    int ddx   = rp_x + (rp_w - ddw - dmonw - dyw - dgap*2) / 2;
    int dmonx = ddx + ddw + dgap;
    int dyx   = dmonx + dmonw + dgap;

    /* ── Nested draw helpers ── */

    void draw_spin_box(int x,int y,int w,int h,
                       const char *val,const char *lbl,int foc){
        uint32_t bdr=foc?C_BORDER_FOCUS:C_BORDER;
        uint32_t bg =foc?C_PANEL:C_INPUT_BG;
        gfx_fill_rect_rounded(x,y,w,h,R_INP,bg);
        gfx_draw_rect_rounded(x,y,w,h,R_INP,bdr);
        if(foc) gfx_draw_rect_rounded(x-1,y-1,w+2,h+2,R_INP+1,C_ACCENT_GLOW);
        int gh=wz_glyphh(13);
        wz_textc(x+w/2,y+(h-gh)/2,val,foc?C_ACCENT:C_T1,bg,13);
        gfx_fill_rect(x,y+h+2,w,14,C_PANEL);
        wz_textc(x+w/2,y+h+3,lbl,C_T3,C_PANEL,11);
    }

    void draw_large_box(int x,int y,int w,const char *val,int foc){
        uint32_t bdr=foc?C_BORDER_FOCUS:C_BORDER;
        uint32_t bg =foc?C_PANEL:C_INPUT_BG;
        gfx_fill_rect_rounded(x,y,w,48,R_INP,bg);
        gfx_draw_rect_rounded(x,y,w,48,R_INP,bdr);
        if(foc) gfx_draw_rect_rounded(x-1,y-1,w+2,50,R_INP+1,C_ACCENT_GLOW);
        int gh=wz_glyphh(20);
        wz_textc(x+w/2,y+(48-gh)/2,val,foc?C_ACCENT:C_T1,bg,20);
    }

    void draw_arr(int cx,int y,int up,int foc){
        uint32_t ac=foc?C_ACCENT:C_T3;
        if(up){
            gfx_fill_rect(cx-1,y,   3,2,ac);
            gfx_fill_rect(cx-2,y+3, 5,2,ac);
            gfx_fill_rect(cx-5,y+6,11,2,ac);
            gfx_fill_rect(cx-7,y+9,15,2,ac);
        } else {
            gfx_fill_rect(cx-7,y,  15,2,ac);
            gfx_fill_rect(cx-5,y+3,11,2,ac);
            gfx_fill_rect(cx-2,y+6, 5,2,ac);
            gfx_fill_rect(cx-1,y+9, 3,2,ac);
        }
    }

    void draw_map(void){
        int mx=lp_x,my=map_y,mw=lp_w,mh=map_h;
        uint32_t ocean=0x4875A8, land=0x6B9E5E, ice=0xD9EEF8;
        gfx_fill_rect(mx,my,mw,mh,ocean);
        /* North America */
        gfx_fill_rect(mx+3*mw/100, my+8*mh/100,  22*mw/100,40*mh/100,land);
        gfx_fill_rect(mx+3*mw/100, my+30*mh/100,  6*mw/100,18*mh/100,land);
        /* Greenland */
        gfx_fill_rect(mx+20*mw/100,my+2*mh/100,   8*mw/100,14*mh/100,ice);
        /* South America */
        gfx_fill_rect(mx+13*mw/100,my+49*mh/100, 14*mw/100,36*mh/100,land);
        /* Europe */
        gfx_fill_rect(mx+42*mw/100,my+7*mh/100,  12*mw/100,20*mh/100,land);
        /* Africa */
        gfx_fill_rect(mx+43*mw/100,my+28*mh/100, 14*mw/100,40*mh/100,land);
        /* Asia */
        gfx_fill_rect(mx+54*mw/100,my+4*mh/100,  38*mw/100,44*mh/100,land);
        gfx_fill_rect(mx+62*mw/100,my+35*mh/100,  7*mw/100,17*mh/100,land);
        gfx_fill_rect(mx+70*mw/100,my+43*mh/100,  9*mw/100,14*mh/100,land);
        /* Australia */
        gfx_fill_rect(mx+73*mw/100,my+60*mh/100, 14*mw/100,22*mh/100,land);
        /* Antarctica */
        gfx_fill_rect(mx,my+88*mh/100,mw,mh-88*mh/100,ice);
        /* Latitude grid lines */
        gfx_hline(mx,my+mh/3,  mw,0x3A6898);
        gfx_hline(mx,my+2*mh/3,mw,0x3A6898);
        /* Timezone band */
        int bsz=mw/26; if(bsz<6)bsz=6;
        int bx=mx+(g_tzp[tz_idx].utc_h+12)*mw/26-bsz/2;
        gfx_fill_rect(bx,my,bsz,mh,0x60B0FF);
        gfx_fill_rect(bx+bsz/2-1,my,2,mh,0xBFDDFF);
        gfx_draw_rect(mx,my,mw,mh,0x2563A0);
    }

    void draw_tz_row(void){
        int rx=lp_x,ry=map_y+map_h+10,rw2=lp_w;
        int bw=(rw2-8)/2;
        gfx_fill_rect(rx,ry,rw2,42,C_PANEL);
        /* Region */
        gfx_fill_rect_rounded(rx,    ry,bw,38,R_INP,C_INPUT_BG);
        gfx_draw_rect_rounded(rx,    ry,bw,38,R_INP,C_BORDER_FOCUS);
        font_atlas_draw_str(rx+8,   ry+4,   "Region",              C_T3,C_INPUT_BG,11);
        font_atlas_draw_str(rx+8,   ry+18,  g_tzp[tz_idx].region,  C_T1,C_INPUT_BG,13);
        /* City */
        int cx2=rx+bw+8;
        gfx_fill_rect_rounded(cx2,  ry,bw,38,R_INP,C_INPUT_BG);
        gfx_draw_rect_rounded(cx2,  ry,bw,38,R_INP,C_BORDER_FOCUS);
        font_atlas_draw_str(cx2+8,  ry+4,   "City",                C_T3,C_INPUT_BG,11);
        font_atlas_draw_str(cx2+8,  ry+18,  g_tzp[tz_idx].city,    C_T1,C_INPUT_BG,13);
    }

    void draw_net_toggle(void){
        gfx_fill_rect(rp_x,net_y,rp_w,44,C_PANEL);
        font_atlas_draw_str(rp_x,net_y+(44-wz_glyphh(13))/2,
                            "Network Time",C_T1,C_PANEL,13);
        int pw=52,ph=26;
        int px=rp_x+rp_w-pw,py=net_y+(44-ph)/2;
        uint32_t pill=net_time?C_ACCENT:0xCBD5E1;
        gfx_fill_rect_rounded(px,py,pw,ph,ph/2,pill);
        int kx=net_time?px+pw-ph+2:px+2;
        gfx_fill_rect_rounded(kx,py+2,ph-4,ph-4,(ph-4)/2,C_PANEL);
        int tlx=net_time?px+4:px+ph+2;
        int tly=py+(ph-wz_glyphh(11))/2;
        font_atlas_draw_str(tlx,tly,net_time?"ON":"OFF",C_PANEL,pill,11);
    }

    void draw_radio_row(void){
        gfx_fill_rect(rp_x,radio_y,rp_w,36,C_PANEL);
        int ow=(rp_w-8)/2,gap=8;
        for(int i=0;i<2;i++){
            int ox=rp_x+i*(ow+gap);
            int sel=(i==0)?use_24h:!use_24h;
            uint32_t bg =sel?C_CARD_SEL_BG :C_INPUT_BG;
            uint32_t bdr=sel?C_CARD_SEL_BDR:C_BORDER;
            gfx_fill_rect_rounded(ox,radio_y,ow,32,R_INP,bg);
            gfx_draw_rect_rounded(ox,radio_y,ow,32,R_INP,bdr);
            gfx_draw_rect_rounded(ox+8,radio_y+10,12,12,6,bdr);
            if(sel) gfx_fill_rect_rounded(ox+11,radio_y+13,6,6,3,C_ACCENT);
            font_atlas_draw_str(ox+24,radio_y+(32-wz_glyphh(13))/2,
                                i==0?"24-hour":"AM/PM",C_T1,bg,13);
        }
    }

    void dt_draw_all(int focus){
        gfx_fill_rect(g_cont_x,g_cont_y,g_cont_w,g_cont_h+FOOTER_H,C_PANEL);
        draw_page_header(loc(S_WZ_DT_TITLE),loc(S_WZ_DT_SUB));
        /* Left panel */
        draw_map();
        draw_tz_row();
        /* Right panel: Network Time */
        draw_net_toggle();
        gfx_fill_rect(rp_x,sep_y,rp_w,1,C_BORDER);
        /* Time label */
        gfx_fill_rect(rp_x,tlbl_y,rp_w,16,C_PANEL);
        font_atlas_draw_str(rp_x,tlbl_y,"Time",C_T2,C_PANEL,13);
        /* Time arrows up */
        gfx_fill_rect(rp_x,tarr_up_y,rp_w,28,C_PANEL);
        draw_arr(thx+thw/2,tarr_up_y+4,1,focus==0);
        draw_arr(tmx+tmw/2,tarr_up_y+4,1,focus==1);
        /* HH:MM boxes */
        gfx_fill_rect(rp_x,time_y-2,rp_w,54,C_PANEL);
        char hbuf[4],mbuf[4];
        int disp_h=hour;
        if(!use_24h){disp_h=hour%12;if(!disp_h)disp_h=12;}
        wz_itoa2(disp_h,hbuf); wz_itoa2(minute,mbuf);
        draw_large_box(thx,time_y,thw,hbuf,focus==0);
        wz_textc(thx+thw+tcolon/2,time_y+(48-wz_glyphh(20))/2,":",C_T2,C_PANEL,20);
        draw_large_box(tmx,time_y,tmw,mbuf,focus==1);
        if(!use_24h){
            const char *ap=(hour>=12)?"PM":"AM";
            int apy=time_y+(48-wz_glyphh(13))/2;
            gfx_fill_rect(tmx+tmw+2,apy-2,34,wz_glyphh(13)+4,C_PANEL);
            font_atlas_draw_str(tmx+tmw+4,apy,ap,C_ACCENT,C_PANEL,13);
        }
        /* Time arrows down */
        gfx_fill_rect(rp_x,tarr_dn_y,rp_w,28,C_PANEL);
        draw_arr(thx+thw/2,tarr_dn_y+4,0,focus==0);
        draw_arr(tmx+tmw/2,tarr_dn_y+4,0,focus==1);
        /* 24h/AM-PM radio */
        draw_radio_row();
        /* Date label */
        gfx_fill_rect(rp_x,dlbl_y,rp_w,16,C_PANEL);
        font_atlas_draw_str(rp_x,dlbl_y,"Date",C_T2,C_PANEL,13);
        /* Date arrows up */
        gfx_fill_rect(rp_x,darr_up_y,rp_w,28,C_PANEL);
        draw_arr(ddx+ddw/2,    darr_up_y+4,1,focus==2);
        draw_arr(dmonx+dmonw/2,darr_up_y+4,1,focus==3);
        draw_arr(dyx+dyw/2,    darr_up_y+4,1,focus==4);
        /* Date spinner boxes */
        gfx_fill_rect(rp_x,date_y-2,rp_w,64,C_PANEL);
        char dbuf[4],ybuf[8];
        wz_itoa2(day,dbuf); wz_itoa(year,ybuf);
        draw_spin_box(ddx,  date_y,ddw,  44,dbuf,              "Day",  focus==2);
        draw_spin_box(dmonx,date_y,dmonw,44,g_mnth_s[month-1],"Month",focus==3);
        draw_spin_box(dyx,  date_y,dyw,  44,ybuf,              "Year", focus==4);
        /* Date arrows down */
        gfx_fill_rect(rp_x,darr_dn_y,rp_w,28,C_PANEL);
        draw_arr(ddx+ddw/2,    darr_dn_y+4,0,focus==2);
        draw_arr(dmonx+dmonw/2,darr_dn_y+4,0,focus==3);
        draw_arr(dyx+dyw/2,    darr_dn_y+4,0,focus==4);
        btn_draw(&bnext,hn); btn_draw(&bback,hb);
    }

    dt_draw_all(0);
    int focus=0;
    for(;;){
        int mx=mouse_get_x(),my=mouse_get_y();
        int cur_btn=(int)(mouse_get_buttons()&1);
        int clicked=cur_btn&&!prev_btn; prev_btn=cur_btn;
        mx=mouse_get_x(); my=mouse_get_y();
        /* Nav buttons take priority — close any open popup first */
        if(clicked&&btn_hov(&bnext,mx,my)){
            taskbar_close_popup();
            g_wz_config.year=year;g_wz_config.month=month;g_wz_config.day=day;
            g_wz_config.hour=hour;g_wz_config.minute=minute; return 1;
        }
        if(clicked&&btn_hov(&bback,mx,my)){taskbar_close_popup();return 0;}
        taskbar_handle_mouse(mx,my,(uint8_t)mouse_get_buttons());

        int nhn=btn_hov(&bnext,mx,my),nhb=btn_hov(&bback,mx,my);
        if(nhn!=hn||nhb!=hb){hn=nhn;hb=nhb;btn_draw(&bnext,hn);btn_draw(&bback,hb);}

        if(clicked){
            /* Network Time toggle */
            {int pw=52,ph=26,px_=rp_x+rp_w-pw,py_=net_y+(44-ph)/2;
             if(mx>=px_&&mx<px_+pw&&my>=py_&&my<py_+ph){
                 net_time=!net_time;dt_draw_all(focus);goto dt_next;}}

            /* Timezone region/city row → cycle */
            {int tz_ry=map_y+map_h+10;
             if(mx>=lp_x&&mx<lp_x+lp_w&&my>=tz_ry&&my<tz_ry+38){
                 tz_idx=(tz_idx+1)%DT_TZ_COUNT;dt_draw_all(focus);goto dt_next;}}

            /* Map click → nearest timezone */
            if(mx>=lp_x&&mx<lp_x+lp_w&&my>=map_y&&my<map_y+map_h){
                int rel=mx-lp_x;
                int ch=rel*26/lp_w-12;
                int best=tz_idx,bd=99;
                for(int i=0;i<DT_TZ_COUNT;i++){
                    int d=g_tzp[i].utc_h-ch;if(d<0)d=-d;
                    if(d<bd){bd=d;best=i;}
                }
                tz_idx=best;dt_draw_all(focus);goto dt_next;
            }

            /* 24h/AM-PM radio */
            {int ow=(rp_w-8)/2,gap=8;
             for(int i=0;i<2;i++){
                 int ox=rp_x+i*(ow+gap);
                 if(mx>=ox&&mx<ox+ow&&my>=radio_y&&my<radio_y+32){
                     use_24h=(i==0);dt_draw_all(focus);goto dt_next;}}}

            /* Hour arrows / focus */
            if(mx>=thx&&mx<thx+thw){
                if(my>=tarr_up_y&&my<tarr_up_y+26){hour=(hour+1)%24;   focus=0;dt_draw_all(focus);goto dt_next;}
                if(my>=tarr_dn_y&&my<tarr_dn_y+26){hour=(hour+23)%24;  focus=0;dt_draw_all(focus);goto dt_next;}
                if(my>=time_y&&my<time_y+48&&focus!=0){focus=0;dt_draw_all(focus);goto dt_next;}
            }
            /* Minute arrows / focus */
            if(mx>=tmx&&mx<tmx+tmw){
                if(my>=tarr_up_y&&my<tarr_up_y+26){minute=(minute+1)%60; focus=1;dt_draw_all(focus);goto dt_next;}
                if(my>=tarr_dn_y&&my<tarr_dn_y+26){minute=(minute+59)%60;focus=1;dt_draw_all(focus);goto dt_next;}
                if(my>=time_y&&my<time_y+48&&focus!=1){focus=1;dt_draw_all(focus);goto dt_next;}
            }
            /* Day arrows / focus */
            if(mx>=ddx&&mx<ddx+ddw){
                if(my>=darr_up_y&&my<darr_up_y+26){if(day<31)day++;else day=1;  focus=2;dt_draw_all(focus);goto dt_next;}
                if(my>=darr_dn_y&&my<darr_dn_y+26){if(day>1)day--;else day=31;  focus=2;dt_draw_all(focus);goto dt_next;}
                if(my>=date_y&&my<date_y+44&&focus!=2){focus=2;dt_draw_all(focus);goto dt_next;}
            }
            /* Month arrows / focus */
            if(mx>=dmonx&&mx<dmonx+dmonw){
                if(my>=darr_up_y&&my<darr_up_y+26){if(month<12)month++;else month=1;  focus=3;dt_draw_all(focus);goto dt_next;}
                if(my>=darr_dn_y&&my<darr_dn_y+26){if(month>1)month--;else month=12;  focus=3;dt_draw_all(focus);goto dt_next;}
                if(my>=date_y&&my<date_y+44&&focus!=3){focus=3;dt_draw_all(focus);goto dt_next;}
            }
            /* Year arrows / focus */
            if(mx>=dyx&&mx<dyx+dyw){
                if(my>=darr_up_y&&my<darr_up_y+26){if(year<2099)year++;  focus=4;dt_draw_all(focus);goto dt_next;}
                if(my>=darr_dn_y&&my<darr_dn_y+26){if(year>2020)year--;  focus=4;dt_draw_all(focus);goto dt_next;}
                if(my>=date_y&&my<date_y+44&&focus!=4){focus=4;dt_draw_all(focus);goto dt_next;}
            }
        }
        {int c=kbd_poll();
         if(c!=-1){
             taskbar_handle_key(c);
             if(c=='\t'){focus=(focus+1)%5;dt_draw_all(focus);}
             else if(c=='\r'||c=='\n'){
                 taskbar_close_popup();
                 g_wz_config.year=year;g_wz_config.month=month;g_wz_config.day=day;
                 g_wz_config.hour=hour;g_wz_config.minute=minute; return 1;
             } else if(c=='+'||c==0x48){
                 if(focus==0)hour=(hour+1)%24;
                 else if(focus==1)minute=(minute+1)%60;
                 else if(focus==2){if(day<31)day++;else day=1;}
                 else if(focus==3){if(month<12)month++;else month=1;}
                 else if(focus==4&&year<2099)year++;
                 dt_draw_all(focus);
             } else if(c=='-'||c==0x50){
                 if(focus==0)hour=(hour+23)%24;
                 else if(focus==1)minute=(minute+59)%60;
                 else if(focus==2){if(day>1)day--;else day=31;}
                 else if(focus==3){if(month>1)month--;else month=12;}
                 else if(focus==4&&year>2020)year--;
                 dt_draw_all(focus);
             }
         }}
        taskbar_tick();
        wz_pause();
        dt_next:;
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * PAGE 4 — Sound
 * ═══════════════════════════════════════════════════════════════════════════ */
#define SND_ROW_H  44
#define SND_MAX     4

static int page_sound(void){
    btn_t bnext={{BTN_NEXT_X,BTN_NEXT_Y,BTN_NEXT_W,BTN_H},"Continue >",1};
    btn_t bback={{BTN_BACK_X,BTN_BACK_Y,BTN_BACK_W,BTN_H},"< Back",0};
    bnext.label=loc(S_CONTINUE); bback.label=loc(S_BACK);
    int hn=0,hb=0,prev_btn=(int)(mouse_get_buttons()&1);

    /* Drain stale keypresses */
    while(kbd_poll()!=-1){}

    /* Outputs */
    sound_dev_t outs[SND_MAX]; int nout=sound_enum_outputs(outs,SND_MAX);
    if(nout<0)nout=0;
    int out_sel=0;
    for(int i=0;i<nout;i++) if(outs[i].is_default){out_sel=i;break;}

    /* Inputs */
    sound_dev_t ins[SND_MAX]; int nin=sound_enum_inputs(ins,SND_MAX);
    if(nin<0)nin=0;
    int in_sel=0;
    for(int i=0;i<nin;i++) if(ins[i].is_default){in_sel=i;break;}

    int vol    =sound_get_volume();
    int muted  =sound_get_mute();
    int mic_vol=sound_get_mic_volume();
    int vol_drag=0, mic_drag=0;

    int lx    =g_cont_x+PAD;
    int out_y =g_cont_y+84;
    int vol_y =out_y+(nout>0?nout*SND_ROW_H:28)+32;
    int in_y  =vol_y+56;                                /* input rows start */
    int mic_y =in_y+(nin>0?nin*SND_ROW_H:28)+10;        /* mic gain slider  */
    int vbar_w=USE_W-60;

    /* Draw one output device row */
    void draw_snd_row(int i,int s){
        int ry=out_y+i*SND_ROW_H;
        uint32_t bg =s?C_CARD_SEL_BG :C_INPUT_BG;
        uint32_t bdr=s?C_CARD_SEL_BDR:C_BORDER;
        gfx_fill_rect_rounded(lx,ry+2,USE_W,SND_ROW_H-4,R_CARD_SM,bg);
        gfx_draw_rect_rounded(lx,ry+2,USE_W,SND_ROW_H-4,R_CARD_SM,bdr);
        if(s) grad_h(lx,ry+2+(SND_ROW_H-4-22)/2,4,22,C_ACCENT,C_ACCENT2);
        uint32_t ic=s?C_ACCENT:C_T3;
        wz_icon_at(lx+20, ry+SND_ROW_H/2, icon_vol_high, ic, 0xFF000000u);
        wz_text(lx+38,ry+(SND_ROW_H-wz_glyphh(13))/2,outs[i].name,
                s?C_T1:C_T2,bg,13);
        if(s){
            int bw=wz_strw("Active",12)+14;
            gfx_fill_rect_rounded(lx+USE_W-bw-8,ry+(SND_ROW_H-18)/2,bw,18,R_BADGE,C_ACCENT);
            wz_textc(lx+USE_W-bw/2-8,ry+(SND_ROW_H-wz_glyphh(12))/2,
                     "Active",C_BTN_FG,C_ACCENT,12);
        }
    }

    /* Draw one input device row */
    void draw_in_row(int i,int s){
        int ry=in_y+i*SND_ROW_H;
        uint32_t bg =s?C_CARD_SEL_BG :C_INPUT_BG;
        uint32_t bdr=s?C_CARD_SEL_BDR:C_BORDER;
        gfx_fill_rect_rounded(lx,ry+2,USE_W,SND_ROW_H-4,R_CARD_SM,bg);
        gfx_draw_rect_rounded(lx,ry+2,USE_W,SND_ROW_H-4,R_CARD_SM,bdr);
        if(s) grad_h(lx,ry+2+(SND_ROW_H-4-22)/2,4,22,C_ACCENT,C_ACCENT2);
        uint32_t ic=s?C_ACCENT:C_T3;
        wz_icon_at(lx+20, ry+SND_ROW_H/2, icon_mic, ic, 0xFF000000u);
        wz_text(lx+38,ry+(SND_ROW_H-wz_glyphh(13))/2,ins[i].name,
                s?C_T1:C_T2,bg,13);
        if(s){
            int bw=wz_strw("Active",12)+14;
            gfx_fill_rect_rounded(lx+USE_W-bw-8,ry+(SND_ROW_H-18)/2,bw,18,R_BADGE,C_ACCENT);
            wz_textc(lx+USE_W-bw/2-8,ry+(SND_ROW_H-wz_glyphh(12))/2,
                     "Active",C_BTN_FG,C_ACCENT,12);
        }
    }

    void draw_vol_sec(void){
        /* ── Output volume ── */
        gfx_fill_rect(lx,vol_y-20,USE_W,100,C_PANEL);
        wz_text(lx,vol_y-18,"Master Volume",C_T2,C_PANEL,12);
        draw_vol_bar(lx,vol_y,vbar_w,vol,muted);
        char vb[8]; wz_itoa(vol,vb); wz_strcat(vb,"%");
        wz_text(lx+vbar_w+10,vol_y-4,vb,C_T1,C_PANEL,13);
        int mw=wz_strw(muted?"Muted":"On",12)+20;
        uint32_t mc=muted?C_VOL_MUTE:C_BTN_SEC_BG;
        gfx_fill_rect_rounded(lx+USE_W-mw,vol_y-8,mw,24,R_BADGE,mc);
        wz_textc(lx+USE_W-mw/2,vol_y-8+(24-wz_glyphh(12))/2,
                 muted?"Muted":"On",muted?C_BTN_FG:C_BTN_SEC_FG,mc,12);
        /* ── Microphone input ── */
        int clear_h=nin*SND_ROW_H+80;
        gfx_fill_rect(lx,in_y-24,USE_W,clear_h,C_PANEL);
        wz_icon_at(lx+10, in_y-12, icon_mic, C_T2, 0xFF000000u);
        wz_text(lx+24,in_y-20,"Microphone Input",C_T2,C_PANEL,12);
        if(nin==0){
            wz_text(lx,in_y+4,"No input devices found.",C_T3,C_PANEL,12);
        } else {
            for(int i=0;i<nin;i++) draw_in_row(i,i==in_sel);
        }
        /* ── Input gain slider ── */
        wz_text(lx,mic_y-18,"Input Gain",C_T2,C_PANEL,12);
        draw_vol_bar(lx,mic_y,vbar_w,mic_vol,0);
        char mb[8]; wz_itoa(mic_vol,mb); wz_strcat(mb,"%");
        wz_text(lx+vbar_w+10,mic_y-4,mb,C_T1,C_PANEL,13);
    }

    gfx_fill_rect(g_cont_x,g_cont_y,g_cont_w,g_cont_h,C_PANEL);
    draw_page_header(loc(S_WZ_SND_TITLE),loc(S_WZ_SND_SUB));
    wz_text(lx,out_y-18,"Audio Output",C_T2,C_PANEL,12);
    if(nout==0){
        wz_text(lx,out_y+4,"No audio adapter found.",C_T3,C_PANEL,12);
    } else {
        for(int i=0;i<nout;i++) draw_snd_row(i,i==out_sel);
    }
    draw_vol_sec();
    btn_draw(&bnext,hn); btn_draw(&bback,hb);

    for(;;){
        int mx=mouse_get_x(),my=mouse_get_y();

        int cur_btn=(int)(mouse_get_buttons()&1);
        int clicked=cur_btn&&!prev_btn; prev_btn=cur_btn;
        mx=mouse_get_x(); my=mouse_get_y();
        /* Nav buttons take priority — close any open popup first */
        if(clicked&&btn_hov(&bnext,mx,my)){taskbar_close_popup();g_wz_config.sound_vol=vol;g_wz_config.sound_mute=muted;return 1;}
        if(clicked&&btn_hov(&bback,mx,my)){taskbar_close_popup();return 0;}
        taskbar_handle_mouse(mx, my, (uint8_t)mouse_get_buttons());

        int nhn=btn_hov(&bnext,mx,my),nhb=btn_hov(&bback,mx,my);
        if(nhn!=hn||nhb!=hb){hn=nhn;hb=nhb;btn_draw(&bnext,hn);btn_draw(&bback,hb);}

        /* Volume drag */
        if(vol_drag&&cur_btn){
            int nv=(mx-lx)*100/vbar_w;
            if(nv<0)nv=0; if(nv>100)nv=100;
            if(nv!=vol){vol=nv;sound_set_volume(vol);draw_vol_sec();}
        }
        /* Mic gain drag */
        if(mic_drag&&cur_btn){
            int nv=(mx-lx)*100/vbar_w;
            if(nv<0)nv=0; if(nv>100)nv=100;
            if(nv!=mic_vol){mic_vol=nv;sound_set_mic_volume(mic_vol);draw_vol_sec();}
        }
        if(!cur_btn){vol_drag=0;mic_drag=0;}

        if(clicked){
            /* Output device rows */
            for(int i=0;i<nout;i++){
                int ry=out_y+i*SND_ROW_H;
                if(mx>=lx&&mx<lx+USE_W&&my>=ry&&my<ry+SND_ROW_H){
                    if(i!=out_sel){int old=out_sel;out_sel=i;draw_snd_row(old,0);draw_snd_row(i,1);sound_set_output(outs[i].id);}
                    break;
                }
            }
            /* Vol bar click */
            if(mx>=lx&&mx<lx+vbar_w&&my>=vol_y-8&&my<vol_y+20){
                int nv=(mx-lx)*100/vbar_w;
                if(nv<0)nv=0; if(nv>100)nv=100;
                vol=nv;vol_drag=1;sound_set_volume(vol);draw_vol_sec();
            }
            /* Mute toggle */
            int mw=wz_strw(muted?"Muted":"On",12)+20;
            if(mx>=lx+USE_W-mw&&mx<lx+USE_W&&my>=vol_y-8&&my<vol_y+16){
                muted=!muted;sound_set_mute(muted);draw_vol_sec();
            }
            /* Input device rows */
            for(int i=0;i<nin;i++){
                int ry=in_y+i*SND_ROW_H;
                if(mx>=lx&&mx<lx+USE_W&&my>=ry&&my<ry+SND_ROW_H){
                    if(i!=in_sel){int old=in_sel;in_sel=i;draw_in_row(old,0);draw_in_row(i,1);sound_set_input(ins[i].id);}
                    break;
                }
            }
            /* Mic gain slider click */
            if(mx>=lx&&mx<lx+vbar_w&&my>=mic_y-8&&my<mic_y+20){
                int nv=(mx-lx)*100/vbar_w;
                if(nv<0)nv=0; if(nv>100)nv=100;
                mic_vol=nv;mic_drag=1;sound_set_mic_volume(mic_vol);draw_vol_sec();
            }
        }
        int c=kbd_poll();
        if(c!=-1){
            taskbar_handle_key(c);
            if(c=='\r'||c=='\n'){taskbar_close_popup();g_wz_config.sound_vol=vol;g_wz_config.sound_mute=muted;return 1;}
            else if(c=='+'||c==0x48){if(vol<100){vol+=5;sound_set_volume(vol);draw_vol_sec();}}
            else if(c=='-'||c==0x50){if(vol>0) {vol-=5;sound_set_volume(vol);draw_vol_sec();}}
            else if(c=='m'||c=='M'){muted=!muted;sound_set_mute(muted);draw_vol_sec();}
        }
        taskbar_tick();
        wz_pause();
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * PAGE 6 — Disk & Partition Setup
 * ═══════════════════════════════════════════════════════════════════════════ */

/* MBR / GPT on-disk structures (packed — read directly from sector buffer) */
typedef struct __attribute__((packed)){
    uint8_t  status;
    uint8_t  chs_s[3];
    uint8_t  type;
    uint8_t  chs_e[3];
    uint32_t lba_start;
    uint32_t lba_count;
} wz_mbr_pe_t;

typedef struct __attribute__((packed)){
    uint64_t sig;           /* "EFI PART" */
    uint32_t rev,hsz,hcrc,res;
    uint64_t my_lba,alt_lba,fst,lst;
    uint8_t  guid[16];
    uint64_t pe_lba;
    uint32_t npe,pes,pcrc;
} wz_gpt_hdr_t;

typedef struct __attribute__((packed)){
    uint8_t  tguid[16],uguid[16];
    uint64_t slba,elba,attr;
    uint16_t name[36];
} wz_gpt_pe_t;

#define WZ_MAX_PARTS  8

typedef struct {
    int      valid;
    int      is_gpt;
    uint64_t start_lba;
    uint64_t size_lba;
    uint8_t  type_byte;   /* MBR type byte; 0xEE = GPT protective */
    char     type_name[28];
} wz_pi_t;

/* Partition colour palette — indexed by type category */
static uint32_t wz_part_col(uint8_t t, int gpt){
    if(gpt)   return 0x0EA5E9; /* GPT: sky-500 accent */
    switch(t){
        case 0x83: return 0x10B981; /* Linux ext   — emerald */
        case 0x82: return 0xF59E0B; /* Linux swap  — amber  */
        case 0x07: return 0x6366F1; /* NTFS/exFAT  — indigo */
        case 0x0B: case 0x0C:
        case 0x06: return 0x8B5CF6; /* FAT16/32    — violet */
        case 0xEF: return 0xEC4899; /* EFI         — pink   */
        case 0x00: return 0xCBD5E1; /* empty       — slate  */
        default:   return 0xF43F5E; /* unknown     — red    */
    }
}

static const char *wz_mbr_type(uint8_t t){
    switch(t){
        case 0x00: return "Empty";
        case 0x05: case 0x0F: return "Extended";
        case 0x06: return "FAT16";
        case 0x07: return "NTFS / exFAT";
        case 0x0B: return "FAT32 CHS";
        case 0x0C: return "FAT32 LBA";
        case 0x82: return "Linux Swap";
        case 0x83: return "Linux";
        case 0xEE: return "GPT Protective";
        case 0xEF: return "EFI System";
        case 0xFD: return "Linux RAID";
        default:   return "Unknown";
    }
}

/* Convert sector count to a compact size string: "32 MB" / "2.4 GB" */
static void wz_secs_to_str(uint64_t secs, char *buf){
    uint64_t mb = secs / 2048;           /* 512-byte sectors → MiB */
    if(mb < 1024){
        char tmp[8]; wz_itoa((int)mb, tmp);
        wz_scopy(buf, tmp, 20);
        wz_strcat(buf, " MB");
    } else {
        uint64_t gb10 = (mb * 10) / 1024; /* tenths of a GiB */
        char tmp[8]; wz_itoa((int)(gb10/10), tmp);
        wz_scopy(buf, tmp, 20);
        wz_strcat(buf, ".");
        tmp[0]='0'+(char)(gb10%10); tmp[1]=0;
        wz_strcat(buf, tmp);
        wz_strcat(buf, " GB");
    }
}

/* Decorative HDD icon drawn with primitives — centred at (cx,cy) */
static void draw_hdd_icon(int cx, int cy, uint32_t body_col){
    int bx=cx-30, by=cy-21, bw=60, bh=42;
    /* body */
    gfx_fill_rect_rounded(bx, by, bw, bh, 8, body_col);
    gfx_draw_rect_rounded(bx, by, bw, bh, 8, 0x2D4470);
    /* inner platter circle */
    gfx_fill_ellipse(cx-6, cy, 14, 14, 0x1A2840);
    gfx_draw_ellipse(cx-6, cy, 14, 14, 0x3A5280);
    /* platter spindle */
    gfx_fill_ellipse(cx-6, cy, 4, 4, C_ACCENT);
    /* arm track lines */
    for(int k=0;k<10;k++)
        gfx_fill_rect(cx+6+k, cy-1, 1, 2, (k<8)?0x1E3A5A:C_ACCENT);
    /* connector notches on right edge */
    for(int j=0;j<3;j++)
        gfx_fill_rect(bx+bw-5, by+8+j*6, 4, 4, 0x0D1A2A);
    /* LED dot top-right */
    gfx_fill_ellipse(bx+bw-10, by+6, 4, 4, C_OK);
}

static int page_partition(void){
    btn_t bnext={{BTN_NEXT_X,BTN_NEXT_Y,BTN_NEXT_W,BTN_H},"Continue >",1};
    btn_t bback={{BTN_BACK_X,BTN_BACK_Y,BTN_BACK_W,BTN_H},"< Back",0};
    bnext.label=loc(S_CONTINUE); bback.label=loc(S_BACK);

    /* ── Layout constants ── */
    int ca_x = g_cont_x + PAD;
    int ca_y = g_cont_y + 96;          /* below page header */
    int ca_w = USE_W;
    int ca_h = g_cont_h - 96 - 12;

    /* Left panel: disk list (38% of width) */
    int lp_w = ca_w * 38 / 100;
    int lp_x = ca_x;

    /* Right panel: partition details (rest) */
    int rp_x = ca_x + lp_w + 12;
    int rp_w = ca_w - lp_w - 12;

    /* ── Scan disks with ATA ── */
    int ndisks = ata_disk_count();
    ata_disk_t disks[4];
    int realdisks = 0;
    for(int i=0;i<ndisks&&i<4;i++){
        if(ata_get_disk(i,&disks[realdisks])==0 && disks[realdisks].present)
            realdisks++;
    }

    /* ── Per-disk partition tables ── */
    static uint8_t sector_buf[512];
    wz_pi_t parts[4][WZ_MAX_PARTS];
    int     nparts[4];
    for(int d=0;d<realdisks;d++){
        nparts[d]=0;
        if(ata_read(d,0,1,sector_buf)!=0) continue;
        /* Check GPT signature at LBA1 */
        uint8_t lba1[512];
        int is_gpt=0;
        if(ata_read(d,1,1,lba1)==0){
            wz_gpt_hdr_t *gh=(wz_gpt_hdr_t*)lba1;
            if(gh->sig==0x5452415020494645ULL) is_gpt=1; /* "EFI PART" LE */
        }
        if(is_gpt){
            /* Read GPT partition array (LBA 2, up to WZ_MAX_PARTS entries) */
            uint8_t gpbuf[512];
            if(ata_read(d,2,1,gpbuf)==0){
                wz_gpt_pe_t *pe=(wz_gpt_pe_t*)gpbuf;
                int max_this=(int)(512/sizeof(wz_gpt_pe_t));
                if(max_this>WZ_MAX_PARTS) max_this=WZ_MAX_PARTS;
                for(int p=0;p<max_this;p++){
                    /* Skip null GUID entries */
                    int nonzero=0;
                    for(int b=0;b<16;b++) if(pe[p].tguid[b]){nonzero=1;break;}
                    if(!nonzero) continue;
                    wz_pi_t *pi=&parts[d][nparts[d]];
                    pi->valid=1; pi->is_gpt=1;
                    pi->start_lba=pe[p].slba;
                    pi->size_lba =pe[p].elba-pe[p].slba+1;
                    pi->type_byte=0xEE;
                    wz_scopy(pi->type_name,"GPT Partition",28);
                    nparts[d]++;
                }
            }
        } else {
            /* MBR partition table at offset 446 */
            wz_mbr_pe_t *mpt=(wz_mbr_pe_t*)(sector_buf+446);
            for(int p=0;p<4;p++){
                if(mpt[p].type==0||mpt[p].lba_count==0) continue;
                wz_pi_t *pi=&parts[d][nparts[d]];
                pi->valid=1; pi->is_gpt=0;
                pi->start_lba=mpt[p].lba_start;
                pi->size_lba =mpt[p].lba_count;
                pi->type_byte=mpt[p].type;
                wz_scopy(pi->type_name,wz_mbr_type(mpt[p].type),28);
                nparts[d]++;
            }
        }
    }

    /* ── State ── */
    int sel_disk  = (g_wz_config.disk_idx>=0&&g_wz_config.disk_idx<realdisks)
                    ? g_wz_config.disk_idx : (realdisks>0?0:-1);
    int sel_part  = g_wz_config.part_idx;
    int fmt_modal = 0;   /* 1 = format-confirm dialog visible */
    int prev_btn  = 0;
    int hn=0,hb=0;

    /* ── Draw helpers (GCC nested) ── */
    void draw_disk_panel(void){
        int card_h = 72;
        int card_gap = 8;
        gfx_fill_rect_rounded(lp_x, ca_y, lp_w, ca_h, R_CARD, C_PANEL);
        gfx_draw_rect_rounded(lp_x, ca_y, lp_w, ca_h, R_CARD, C_BORDER);

        int gy = ca_y + 10;
        wz_text(lp_x+12, gy, "Select Disk", C_T2, C_PANEL, 11);
        gy += wz_glyphh(11) + 8;

        if(realdisks==0){
            wz_textc(lp_x+lp_w/2, gy+20, "No disks found", C_T3, C_PANEL, 12);
            return;
        }

        for(int d=0;d<realdisks;d++){
            int sel=(d==sel_disk);
            uint32_t cbg=sel?C_CARD_SEL_BG:C_INPUT_BG;
            uint32_t cbdr=sel?C_CARD_SEL_BDR:C_BORDER;
            int cx2=lp_x+10, cw2=lp_w-20;
            gfx_fill_rect_rounded(cx2, gy, cw2, card_h, R_CARD_SM, cbg);
            gfx_draw_rect_rounded(cx2, gy, cw2, card_h, R_CARD_SM, cbdr);

            /* HDD icon */
            draw_hdd_icon(cx2+36, gy+card_h/2, sel?0x1A3A5A:0x1A2640);

            /* Disk info text */
            int tx2=cx2+76, tgy=gy+10;
            char label[12]; label[0]='s';label[1]='d';label[2]='a'+(char)d;label[3]=0;
            wz_text(tx2, tgy, label, sel?C_ACCENT:C_T1, cbg, 13);
            tgy+=wz_glyphh(13)+2;
            /* model (truncate at 18 chars) */
            char model[20];
            wz_scopy(model, disks[d].model, 19);
            wz_text(tx2, tgy, model, C_T2, cbg, 11);
            tgy+=wz_glyphh(11)+2;
            /* size */
            uint64_t secs=disks[d].lba48_sectors?disks[d].lba48_sectors:disks[d].lba28_sectors;
            char szstr[24]; szstr[0]=0; wz_secs_to_str(secs, szstr);
            wz_text(tx2, tgy, szstr, C_T3, cbg, 11);

            /* partition count badge */
            char pbadge[8]; pbadge[0]='0'+(char)nparts[d];
            pbadge[1]=' '; pbadge[2]='p'; pbadge[3]='t'; pbadge[4]='s'; pbadge[5]=0;
            wz_text(tx2+60, tgy, pbadge, sel?C_ACCENT:C_T3, cbg, 11);

            gy += card_h + card_gap;
        }
    }

    void draw_part_panel(void){
        gfx_fill_rect_rounded(rp_x, ca_y, rp_w, ca_h, R_CARD, C_PANEL);
        gfx_draw_rect_rounded(rp_x, ca_y, rp_w, ca_h, R_CARD, C_BORDER);

        int gy = ca_y + 10;
        wz_text(rp_x+12, gy, "Partition Layout", C_T2, C_PANEL, 11);
        gy += wz_glyphh(11) + 10;

        if(sel_disk<0||realdisks==0){
            wz_textc(rp_x+rp_w/2, gy+40, "No disk selected", C_T3, C_PANEL, 12);
            return;
        }

        /* Disk usage bar */
        int bar_x=rp_x+12, bar_y=gy, bar_w=rp_w-24, bar_h=18;
        uint64_t total_secs=disks[sel_disk].lba48_sectors?
                            disks[sel_disk].lba48_sectors:
                            disks[sel_disk].lba28_sectors;
        /* Background (free space) */
        gfx_fill_rect_rounded(bar_x, bar_y, bar_w, bar_h, 4, C_BORDER);

        if(total_secs>0 && nparts[sel_disk]>0){
            for(int p=0;p<nparts[sel_disk];p++){
                wz_pi_t *pi=&parts[sel_disk][p];
                int px=(int)((uint64_t)bar_w * pi->start_lba / total_secs);
                int pw=(int)((uint64_t)bar_w * pi->size_lba  / total_secs);
                if(pw<2) pw=2;
                if(px+pw>bar_w) pw=bar_w-px;
                uint32_t col=wz_part_col(pi->type_byte, pi->is_gpt);
                gfx_fill_rect(bar_x+px, bar_y, pw, bar_h, col);
                /* selected highlight */
                if(p==sel_part)
                    gfx_draw_rect(bar_x+px, bar_y, pw, bar_h, C_T1);
            }
        }
        gfx_draw_rect_rounded(bar_x, bar_y, bar_w, bar_h, 4, C_BORDER);
        gy += bar_h + 12;

        /* Partition rows */
        int row_h=36, row_gap=4;
        if(nparts[sel_disk]==0){
            wz_textc(rp_x+rp_w/2, gy+20, "No partitions found", C_T3, C_PANEL, 12);
        } else {
            for(int p=0;p<nparts[sel_disk];p++){
                wz_pi_t *pi=&parts[sel_disk][p];
                int sel=(p==sel_part);
                uint32_t rbg=sel?C_CARD_SEL_BG:C_INPUT_BG;
                uint32_t rbdr=sel?C_CARD_SEL_BDR:C_BORDER;
                int rx=rp_x+8, rw=rp_w-16;
                gfx_fill_rect_rounded(rx, gy, rw, row_h, 6, rbg);
                gfx_draw_rect_rounded(rx, gy, rw, row_h, 6, rbdr);

                /* colour swatch */
                uint32_t pcol=wz_part_col(pi->type_byte, pi->is_gpt);
                gfx_fill_rect_rounded(rx+6, gy+(row_h-14)/2, 10, 14, 3, pcol);

                /* type + size */
                int ty2=gy+(row_h-wz_glyphh(12))/2;
                wz_text(rx+22, ty2, pi->type_name, sel?C_ACCENT:C_T1, rbg, 12);

                char szstr[24]; szstr[0]=0;
                wz_secs_to_str(pi->size_lba, szstr);
                int sw=wz_strw(szstr, 12);
                wz_text(rx+rw-sw-8, ty2, szstr, C_T2, rbg, 12);

                /* install target star */
                if(g_wz_config.disk_idx==sel_disk&&g_wz_config.part_idx==p){
                    wz_text(rx+rw-sw-28, ty2, "*", C_OK, rbg, 13);
                }

                gy += row_h + row_gap;
            }
        }

        /* Action buttons */
        gy = ca_y + ca_h - 50;
        int ab_w=(rp_w-24)/2, ab_h=34;
        int ab1x=rp_x+8, ab2x=rp_x+12+ab_w;

        /* "Set Install Target" — accent (only enabled if partition selected) */
        int can_set=(sel_part>=0&&sel_part<nparts[sel_disk]);
        uint32_t ab1bg = can_set?C_ACCENT:C_BORDER;
        gfx_fill_rect_rounded(ab1x, gy, ab_w, ab_h, 6, ab1bg);
        wz_textc(ab1x+ab_w/2, gy+(ab_h-wz_glyphh(11))/2,
                 "Set Install Target", C_BTN_FG, ab1bg, 11);

        /* "Format Disk" — danger outline */
        uint32_t ab2bg=g_wz_config.format_disk?C_ERR:C_PANEL;
        uint32_t ab2fg=g_wz_config.format_disk?C_BTN_FG:C_ERR;
        gfx_fill_rect_rounded(ab2x, gy, ab_w, ab_h, 6, ab2bg);
        gfx_draw_rect_rounded(ab2x, gy, ab_w, ab_h, 6, C_ERR);
        wz_textc(ab2x+ab_w/2, gy+(ab_h-wz_glyphh(11))/2,
                 g_wz_config.format_disk?"Format: ON":"Format Disk", ab2fg, ab2bg, 11);
    }

    void draw_fmt_modal(void){
        int mw=380, mh=164;
        int mx2=(g_cont_x+g_cont_w-mw)/2;
        int my2=(g_cont_y+g_cont_h-mh)/2;
        /* shadow */
        gfx_fill_rect_rounded(mx2+4, my2+4, mw, mh, 12, 0x00000030);
        /* body */
        gfx_fill_rect_rounded(mx2, my2, mw, mh, 12, C_PANEL);
        gfx_draw_rect_rounded(mx2, my2, mw, mh, 12, C_ERR);

        int ty2=my2+18;
        wz_textc(mx2+mw/2, ty2, "Format Disk?", C_ERR, C_PANEL, 14);
        ty2+=wz_glyphh(14)+8;
        wz_textc(mx2+mw/2, ty2, "All data on this disk will be erased", C_T2, C_PANEL, 12);
        ty2+=wz_glyphh(12)+4;
        wz_textc(mx2+mw/2, ty2, "during installation. This cannot be undone.", C_T2, C_PANEL, 12);

        int bw2=140, bh2=34, bgy=my2+mh-bh2-14;
        int b1x=mx2+mw/2-bw2-8;
        int b2x=mx2+mw/2+8;
        /* Cancel */
        gfx_fill_rect_rounded(b1x, bgy, bw2, bh2, 6, C_INPUT_BG);
        gfx_draw_rect_rounded(b1x, bgy, bw2, bh2, 6, C_BORDER);
        wz_textc(b1x+bw2/2, bgy+(bh2-wz_glyphh(12))/2, "Cancel", C_T2, C_INPUT_BG, 12);
        /* Yes, Format */
        gfx_fill_rect_rounded(b2x, bgy, bw2, bh2, 6, C_ERR);
        wz_textc(b2x+bw2/2, bgy+(bh2-wz_glyphh(12))/2, "Yes, Format", C_BTN_FG, C_ERR, 12);
    }

    void full_redraw(void){
        draw_page_header(loc(S_WZ_DISK_TITLE),loc(S_WZ_DISK_SUB));
        draw_disk_panel();
        draw_part_panel();
        btn_draw(&bnext, hn); btn_draw(&bback, hb);
        if(fmt_modal) draw_fmt_modal();
    }

    full_redraw();

    for(;;){
        int mx=mouse_get_x(), my=mouse_get_y();
        int cur_btn=(int)(mouse_get_buttons()&1);
        int clicked=cur_btn&&!prev_btn; prev_btn=cur_btn;

        /* ── Nav buttons take priority (no popup here, but keep pattern) ── */
        if(!fmt_modal){
            if(clicked&&btn_hov(&bnext,mx,my)){
                g_wz_config.disk_idx=sel_disk; g_wz_config.part_idx=sel_part;
                if(sel_part>=0&&sel_part<nparts[sel_disk])
                    g_wz_config.part_lba=parts[sel_disk][sel_part].start_lba;
                return 1;
            }
            if(clicked&&btn_hov(&bback,mx,my)) return 0;
        }
        taskbar_handle_mouse(mx, my, (uint8_t)mouse_get_buttons());

        /* ── Hover on nav buttons ── */
        if(!fmt_modal){
            int nhn=btn_hov(&bnext,mx,my), nhb=btn_hov(&bback,mx,my);
            if(nhn!=hn||nhb!=hb){ hn=nhn; hb=nhb; btn_draw(&bnext,hn); btn_draw(&bback,hb); }
        }

        if(clicked){
            /* ── Format confirmation modal ── */
            if(fmt_modal){
                int mw=380, mh=164;
                int mdx=(g_cont_x+g_cont_w-mw)/2;
                int mdy=(g_cont_y+g_cont_h-mh)/2;
                int bw2=140, bh2=34, bgy=mdy+mh-bh2-14;
                int b2x=mdx+mw/2+8;
                if(mx>=b2x&&mx<b2x+bw2&&my>=bgy&&my<bgy+bh2){
                    /* "Yes, Format" */
                    g_wz_config.format_disk=1;
                    fmt_modal=0;
                    full_redraw();
                } else {
                    /* Cancel (anywhere outside "Yes") */
                    fmt_modal=0;
                    full_redraw();
                }
                continue;
            }

            /* ── Disk selection cards ── */
            if(mx>=lp_x&&mx<lp_x+lp_w&&my>=ca_y&&my<ca_y+ca_h){
                int gy=ca_y+10+wz_glyphh(11)+8;
                int card_h=72, card_gap=8;
                for(int d=0;d<realdisks;d++){
                    if(my>=gy&&my<gy+card_h){
                        if(sel_disk!=d){ sel_disk=d; sel_part=-1; full_redraw(); }
                        break;
                    }
                    gy+=card_h+card_gap;
                }
            }

            /* ── Partition rows ── */
            if(sel_disk>=0&&mx>=rp_x&&mx<rp_x+rp_w){
                int gy=ca_y+10+wz_glyphh(11)+10+18+12; /* after bar */
                int row_h=36, row_gap=4;
                for(int p=0;p<nparts[sel_disk];p++){
                    if(my>=gy&&my<gy+row_h){
                        if(sel_part!=p){ sel_part=p; full_redraw(); }
                        break;
                    }
                    gy+=row_h+row_gap;
                }
            }

            /* ── Action buttons ── */
            if(sel_disk>=0){
                int gy=ca_y+ca_h-50;
                int ab_w=(rp_w-24)/2, ab_h=34;
                int ab1x=rp_x+8, ab2x=rp_x+12+ab_w;
                int can_set=(sel_part>=0&&sel_part<nparts[sel_disk]);
                /* Set Install Target */
                if(can_set&&mx>=ab1x&&mx<ab1x+ab_w&&my>=gy&&my<gy+ab_h){
                    g_wz_config.disk_idx=sel_disk;
                    g_wz_config.part_idx=sel_part;
                    g_wz_config.part_lba=parts[sel_disk][sel_part].start_lba;
                    full_redraw();
                }
                /* Format Disk */
                if(mx>=ab2x&&mx<ab2x+ab_w&&my>=gy&&my<gy+ab_h){
                    if(g_wz_config.format_disk){
                        /* Toggle off */
                        g_wz_config.format_disk=0;
                        full_redraw();
                    } else {
                        fmt_modal=1;
                        draw_fmt_modal();
                    }
                }
            }
        }

        /* ── Keyboard ── */
        int c=kbd_poll();
        if(c!=-1){
            taskbar_handle_key(c);
            if(fmt_modal){
                if(c==0x1B){ fmt_modal=0; full_redraw(); } /* ESC = cancel */
            } else {
                if(c=='\r'||c=='\n'){
                    g_wz_config.disk_idx=sel_disk; g_wz_config.part_idx=sel_part;
                    if(sel_part>=0&&sel_part<nparts[sel_disk])
                        g_wz_config.part_lba=parts[sel_disk][sel_part].start_lba;
                    return 1;
                }
            }
        }
        taskbar_tick();
        wz_pause();
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Config save — write settings to chosen partition after wizard completes
 * ═══════════════════════════════════════════════════════════════════════════ */
static void wz_save_config(void){
    if(g_wz_config.disk_idx < 0 || g_wz_config.part_lba == 0){
        serial_puts("[CFG] No install target — config not saved.\n");
        return;
    }

    /* Build the 512-byte config block */
    static ocarina_cfg_t cfg;  /* static so it doesn't blow the stack */
    for(int i=0;i<(int)sizeof(cfg);i++) ((uint8_t*)&cfg)[i]=0;

    cfg.magic   = OCARINA_CFG_MAGIC;
    cfg.version = OCARINA_CFG_VERSION;

    /* Locale */
    wz_scopy(cfg.language,   g_wz_config.language,   16);
    wz_scopy(cfg.kbd_layout, g_wz_config.kbd_layout,  8);

    /* Taskbar keyboard layout manager state */
    { int ka[4]; int kn=0, kd=0;
      taskbar_get_kbd_layouts(ka, &kn, &kd);
      for(int i=0;i<4;i++) cfg.kb_active[i]=(int32_t)ka[i];
      cfg.kb_nactive=(int32_t)kn; cfg.kb_default=(int32_t)kd; }

    /* Account */
    wz_scopy(cfg.username, g_wz_config.username, 64);

    /* Date & Time */
    cfg.year   = g_wz_config.year;
    cfg.month  = g_wz_config.month;
    cfg.day    = g_wz_config.day;
    cfg.hour   = g_wz_config.hour;
    cfg.minute = g_wz_config.minute;

    /* Sound */
    cfg.sound_vol  = g_wz_config.sound_vol;
    cfg.sound_mute = g_wz_config.sound_mute;

    /* Install target */
    cfg.disk_idx = g_wz_config.disk_idx;
    cfg.part_idx = g_wz_config.part_idx;
    cfg.part_lba = g_wz_config.part_lba;

    /* Checksum */
    cfg.checksum = ocarina_cfg_checksum(&cfg);

    /* Write to disk */
    uint32_t lba = g_wz_config.part_lba + OCARINA_CFG_LBA_OFFSET;
    int r = ata_write(g_wz_config.disk_idx, lba, 1, &cfg);
    if(r == 0)
        serial_puts("[CFG] Config saved to partition.\n");
    else
        serial_puts("[CFG] ata_write failed — config NOT saved.\n");
}

/* ═══════════════════════════════════════════════════════════════════════════
 * PAGE 7 — Done  (summary card)
 * ═══════════════════════════════════════════════════════════════════════════ */
static int page_done(void){
    int sbw=wz_strw(loc(S_START),13)+40;
    btn_t bstart={{BTN_NEXT_X-(sbw-BTN_NEXT_W),BTN_NEXT_Y,sbw,BTN_H},
                   "Start OcarinaOs",1};
    bstart.label=loc(S_START);
    btn_t bback ={{BTN_BACK_X,BTN_BACK_Y,BTN_BACK_W,BTN_H},"< Back",0};
    bback.label=loc(S_BACK);
    int hs=0,hb=0,prev_btn=(int)(mouse_get_buttons()&1);

    /* Drain stale keypresses — critical: prevents Enter from previous page
     * immediately triggering "Start OcarinaOs" and skipping this page.    */
    while(kbd_poll()!=-1){}

    gfx_fill_rect(g_cont_x,g_cont_y,g_cont_w,g_cont_h,C_PANEL);

    /* success ring */
    int cx=g_cont_x+g_cont_w/2, iy=g_cont_y+28;
    gfx_fill_ellipse(cx,iy+30,32,32,C_OK_BG);
    gfx_draw_ellipse(cx,iy+30,32,32,C_OK);
    /* checkmark */
    for(int t=0;t<2;t++){
        for(int k=0;k<8;k++) gfx_fill_rect(cx-10+k+t,iy+30+5-k,1,2,C_OK);
        for(int k=0;k<14;k++) gfx_fill_rect(cx-3 +k+t,iy+30+5-k,1,2,C_OK);
    }
    wz_textc(cx,iy+70,loc(S_WZ_DONE_TITLE),C_T1,C_PANEL,20);
    wz_textc(cx,iy+96,loc(S_WZ_DONE_SUB),C_T2,C_PANEL,13);

    /* summary card */
    int scx=g_cont_x+PAD, scy=iy+116, scw=USE_W, row_h=32;
    int nrows=5, sch=nrows*row_h+12;
    gfx_fill_rect_rounded(scx,scy,scw,sch,R_CARD,C_INPUT_BG);
    gfx_draw_rect_rounded(scx,scy,scw,sch,R_CARD,C_BORDER);

    char datebuf[32]="";
    char yb[8],mb2[4],db[4];
    wz_itoa(g_wz_config.year,yb); wz_itoa2(g_wz_config.month,mb2); wz_itoa2(g_wz_config.day,db);
    wz_strcat(datebuf,yb); wz_strcat(datebuf,"-"); wz_strcat(datebuf,mb2);
    wz_strcat(datebuf,"-"); wz_strcat(datebuf,db);

    char timebuf[8]="";
    char hb2[4],minb[4];
    wz_itoa2(g_wz_config.hour,hb2); wz_itoa2(g_wz_config.minute,minb);
    wz_strcat(timebuf,hb2); wz_strcat(timebuf,":"); wz_strcat(timebuf,minb);

    char volbuf[12]="";
    if(g_wz_config.sound_mute) wz_scopy(volbuf,"Muted",12);
    else{ wz_itoa(g_wz_config.sound_vol,volbuf); wz_strcat(volbuf,"%"); }

    const char *keys[5]={"User","Keyboard","Date","Time","Volume"};
    const char *vals[5]={g_wz_config.username,g_wz_config.kbd_layout,datebuf,timebuf,volbuf};

    for(int i=0;i<nrows;i++){
        int ry=scy+6+i*row_h;
        /* subtle row divider */
        if(i>0) gfx_fill_rect(scx+12,ry-1,scw-24,1,C_BORDER);
        wz_text(scx+16,ry+(row_h-wz_glyphh(11))/2,keys[i],C_T3,C_INPUT_BG,11);
        wz_text(scx+130,ry+(row_h-wz_glyphh(13))/2,vals[i],C_T1,C_INPUT_BG,13);
    }

    btn_draw(&bstart,hs); btn_draw(&bback,hb);

    for(;;){
        int mx=mouse_get_x(),my=mouse_get_y();

        int cur_btn=(int)(mouse_get_buttons()&1);
        int clicked=cur_btn&&!prev_btn; prev_btn=cur_btn;
        mx=mouse_get_x(); my=mouse_get_y();
        /* Nav buttons take priority — close any open popup first */
        if(clicked&&btn_hov(&bstart,mx,my)){
            taskbar_close_popup();
            g_wz_config.completed=1;
            wz_save_config();
            return 1;
        }
        if(clicked&&btn_hov(&bback,mx,my)){taskbar_close_popup();return 0;}
        taskbar_handle_mouse(mx,my,(uint8_t)mouse_get_buttons());

        int nhs=btn_hov(&bstart,mx,my),nhb=btn_hov(&bback,mx,my);
        if(nhs!=hs||nhb!=hb){hs=nhs;hb=nhb;btn_draw(&bstart,hs);btn_draw(&bback,hb);}

        int c=kbd_poll();
        if(c!=-1){
            taskbar_handle_key(c);
            if(c=='\r'||c=='\n'){
                taskbar_close_popup();
                g_wz_config.completed=1;
                wz_save_config();
                return 1;
            }
        }
        taskbar_tick();
        wz_pause();
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Repaint callback — called by taskbar.c when it needs to erase a popup.
 * Redraws the sidebar + content panel so the area the popup covered is
 * restored correctly instead of going black.
 * ═══════════════════════════════════════════════════════════════════════════ */
static void wz_repaint_region(int x, int y, int w, int h){
    (void)x;(void)y;(void)w;(void)h;
    /* The wizard surface already has the correct page content — do NOT
     * clear it.  Just redraw footer (which popup may have obscured) and
     * the taskbar strip itself. */
    btn_t bback = {{BTN_BACK_X,BTN_BACK_Y,BTN_BACK_W,BTN_H},"< Back",0};
    btn_t bnext  = {{BTN_NEXT_X,BTN_NEXT_Y,BTN_NEXT_W,BTN_H},"Continue >",1};
    if(g_current_page == NUM_PAGES-1){
        int sw2=wz_strw("Start OcarinaOs",13)+40;
        bnext=(btn_t){{BTN_NEXT_X-(sw2-BTN_NEXT_W),BTN_NEXT_Y,sw2,BTN_H},
                      "Start OcarinaOs",1};
    }
    draw_footer(g_current_page, &bback, &bnext, 0, 0);
    taskbar_draw();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Entry point
 * ═══════════════════════════════════════════════════════════════════════════ */
void setup_wizard_run(void){
    g_sw=(int)fb_get_width();
    g_sh=(int)fb_get_height();

    /* Full-screen layout */
    g_cont_x = SIDEBAR_W;
    g_cont_y = 0;
    g_cont_w = g_sw - SIDEBAR_W;
    g_tb_y   = g_sh - TB_H;
    g_foot_y = g_tb_y - FOOTER_H;
    g_cont_h = g_foot_y;

    /* Font sizes */
    font_atlas_init(10);
    font_atlas_init(11);
    font_atlas_init(12);
    font_atlas_init(13);
    font_atlas_init(14);
    font_atlas_init(16);
    font_atlas_init(20);
    font_atlas_init(22);

    /* Taskbar must be up first */
    taskbar_init();

    /* Register repaint callback so popup close/switch redraws the wizard
     * page underneath instead of leaving a black rectangle.               */
    taskbar_set_repaint_cb(wz_repaint_region);

    /* Allocate full-screen OPAQUE surface (z=50, below taskbar at z=100) */
    g_wz_surface = surface_create(0, 0, g_sw, g_sh, 50, BLEND_OPAQUE);
    if (!g_wz_surface)
        serial_puts("[Wizard] Warning: surface alloc failed, drawing direct to FB.\n");

    /* Push wizard surface as render target for the entire wizard session.
     * Taskbar push/pop correctly nests on top of this via the RT stack. */
    wz_push();

    serial_puts("[Wizard] Starting full-screen wizard.\n");

    gfx_fill_rect(0,0,g_sw,g_sh,C_BG);

    /* Drain keyboard buffer between page transitions — prevents an Enter key
     * pressed on one page from immediately firing on the next page's event
     * loop (which would cause the wizard to skip through all pages at once). */
    int page=0;
    while(page<NUM_PAGES){
        /* Drain keyboard buffer and wait for mouse button release so a click
         * on one page's Continue cannot immediately fire on the next page. */
        { int s=256; while(kbd_poll()!=-1&&--s>0); }
        { int s=200000; while((mouse_get_buttons()&1)&&--s>0); }

        btn_t bback={{BTN_BACK_X,BTN_BACK_Y,BTN_BACK_W,BTN_H},"< Back",0};
        btn_t bnext;
        if(page==NUM_PAGES-1){
            int sw2=wz_strw("Start OcarinaOs",13)+40;
            bnext=(btn_t){{BTN_NEXT_X-(sw2-BTN_NEXT_W),BTN_NEXT_Y,sw2,BTN_H},
                           "Start OcarinaOs",1};
        } else {
            bnext=(btn_t){{BTN_NEXT_X,BTN_NEXT_Y,BTN_NEXT_W,BTN_H},"Continue >",1};
        }

        draw_chrome(page,&bback,&bnext,0,0);

        g_current_page = page;   /* keep repaint callback in sync */
        int dir=0;
        switch(page){
            case 0: dir=page_welcome();  break;
            case 1: dir=page_language(); break;
            case 2: dir=page_account();  break;
            case 3: dir=page_keyboard();   break;
            case 4: dir=page_datetime();   break;
            case 5: dir=page_sound();      break;
            case 6: dir=page_partition();  break;
            case 7: dir=page_done();       break;
            default: dir=1; break;
        }

        if(dir>0) page++;
        else if(page>0) page--;
    }

    /* Pop wizard render target and free its surface */
    wz_pop();
    surface_destroy(g_wz_surface);
    g_wz_surface = NULL;

    serial_puts("[Wizard] Done. User=");
    serial_puts(g_wz_config.username);
    serial_puts("  Layout=");
    serial_puts(g_wz_config.kbd_layout);
    serial_puts("\n");
}