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
#include "../../hal/fb.h"
#include "../../hal/gfx.h"
#include "../../hal/font_atlas.h"
#include "../../hal/serial.h"
#include "../../hal/kbd.h"
#include "../../hal/kbd_layout.h"
#include "../../hal/mouse.h"
#include "../../hal/sound.h"
#include "../gui/compositor.h"
#include "../gui/surface.h"
#include "assets/tray_icons.h"   /* pre-rasterized Material Design icon masks */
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
#define NUM_PAGES     6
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
    .kbd_layout = "us",
    .year=2026,.month=3,.day=14,
    .hour=12,  .minute=0,
    .sound_vol=75,.sound_mute=0,.sound_skip=0,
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
    "Welcome","Account","Keyboard","Date & Time","Sound","Done"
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
    int hn=0,prev_btn=0;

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
    wz_text(lx+38,ity,"Wi-Fi  \xb7  Bluetooth  \xb7  LAN  available in the tray",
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
        int nhn=btn_hov(&bnext,mx,my);
        if(nhn!=hn){hn=nhn;btn_draw(&bnext,hn);}
        if(clicked&&btn_hov(&bnext,mx,my)) return 1;
        int c=kbd_poll(); if(c=='\r'||c=='\n') return 1;
        taskbar_tick();
        wz_pause();
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * PAGE 1 — Account
 * ═══════════════════════════════════════════════════════════════════════════ */
static int page_account(void){
    btn_t bnext={{BTN_NEXT_X,BTN_NEXT_Y,BTN_NEXT_W,BTN_H},"Continue >",1};
    btn_t bback={{BTN_BACK_X,BTN_BACK_Y,BTN_BACK_W,BTN_H},"< Back",0};
    int hn=0,hb=0,prev_btn=0;

    /* Drain stale keypresses */
    while(kbd_poll()!=-1){}

    int field_x=g_cont_x+PAD, field_w=USE_W, field_h=44;
    int uy=g_cont_y+100, py2=uy+field_h+36;

    inp_t uname={{field_x,uy,field_w,field_h},"",0,1,0,"pl. alice"};
    inp_t passw={{field_x,py2,field_w,field_h},"",0,0,1,"Leave empty to skip"};
    wz_scopy(uname.buf,g_wz_config.username,64);
    uname.len=wz_slen(uname.buf);

    char errmsg[64]="";

    #define REDRAW_ACCOUNT() do{ \
        gfx_fill_rect(g_cont_x,g_cont_y,g_cont_w,g_cont_h,C_PANEL); \
        draw_page_header("User Account","Choose a username for this system."); \
        wz_text(field_x,uy-18,"Username",C_T2,C_PANEL,12); \
        inp_draw(&uname); \
        if(errmsg[0]) wz_text(field_x,uy+field_h+6,errmsg,C_ERR,C_PANEL,12); \
        wz_text(field_x,py2-18,"Password -- optional",C_T2,C_PANEL,12); \
        inp_draw(&passw); \
        btn_draw(&bnext,hn); btn_draw(&bback,hb); \
    }while(0)

    REDRAW_ACCOUNT();

    for(;;){
        int mx=mouse_get_x(),my=mouse_get_y();

        int cur_btn=(int)(mouse_get_buttons()&1);
        int clicked=cur_btn&&!prev_btn; prev_btn=cur_btn;
        mx=mouse_get_x(); my=mouse_get_y();

        int nhn=btn_hov(&bnext,mx,my),nhb=btn_hov(&bback,mx,my);
        if(nhn!=hn||nhb!=hb){hn=nhn;hb=nhb;btn_draw(&bnext,hn);btn_draw(&bback,hb);}

        if(clicked){
            if(hit(&uname.r,mx,my)){uname.focused=1;passw.focused=0;inp_draw(&uname);inp_draw(&passw);}
            if(hit(&passw.r,mx,my)){passw.focused=1;uname.focused=0;inp_draw(&uname);inp_draw(&passw);}
            if(btn_hov(&bnext,mx,my)){
                if(uname.len==0){wz_scopy(errmsg,"Username cannot be empty.",64);REDRAW_ACCOUNT();}
                else{wz_scopy(g_wz_config.username,uname.buf,64);return 1;}
            }
            if(btn_hov(&bback,mx,my)) return 0;
        }
        int c=kbd_poll();
        if(c!=-1){
            if(c=='\r'||c=='\n'){
                if(uname.focused){
                    if(uname.len==0){wz_scopy(errmsg,"Username cannot be empty.",64);REDRAW_ACCOUNT();}
                    else{passw.focused=1;uname.focused=0;inp_draw(&uname);inp_draw(&passw);}
                } else {
                    if(uname.len>0){wz_scopy(g_wz_config.username,uname.buf,64);return 1;}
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
    int hn=0,hb=0,prev_btn=0;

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
    draw_page_header("Keyboard Layout","Choose your keyboard layout.");
    for(int i=0;i<4;i++) draw_kbd_card(i,i==sel);
    btn_draw(&bnext,hn); btn_draw(&bback,hb);

    for(;;){
        int mx=mouse_get_x(),my=mouse_get_y();

        int cur_btn=(int)(mouse_get_buttons()&1);
        int clicked=cur_btn&&!prev_btn; prev_btn=cur_btn;
        mx=mouse_get_x(); my=mouse_get_y();

        int nhn=btn_hov(&bnext,mx,my),nhb=btn_hov(&bback,mx,my);
        if(nhn!=hn||nhb!=hb){hn=nhn;hb=nhb;btn_draw(&bnext,hn);btn_draw(&bback,hb);}

        if(clicked){
            if(btn_hov(&bnext,mx,my)){
                wz_scopy(g_wz_config.kbd_layout,g_kbd_layouts[sel].id,8);
                kbd_set_layout(g_kbd_layouts[sel].id); return 1;
            }
            if(btn_hov(&bback,mx,my)) return 0;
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
        if(c=='\r'||c=='\n'){wz_scopy(g_wz_config.kbd_layout,g_kbd_layouts[sel].id,8);kbd_set_layout(g_kbd_layouts[sel].id);return 1;}
        taskbar_tick();
        wz_pause();
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * PAGE 3 — Date & Time  (five spinners)
 * ═══════════════════════════════════════════════════════════════════════════ */
static int page_datetime(void){
    btn_t bnext={{BTN_NEXT_X,BTN_NEXT_Y,BTN_NEXT_W,BTN_H},"Continue >",1};
    btn_t bback={{BTN_BACK_X,BTN_BACK_Y,BTN_BACK_W,BTN_H},"< Back",0};
    int hn=0,hb=0,prev_btn=0;
    /* Drain stale keypresses */
    while(kbd_poll()!=-1){}
    int focus=0;
    int vals[5]={g_wz_config.year,g_wz_config.month,g_wz_config.day,
                 g_wz_config.hour,g_wz_config.minute};
    static const int vmin[5]={2020,1,1,0,0},vmax[5]={2099,12,31,23,59};
    static const char *vlbl[5]={"Year","Month","Day","Hour","Minute"};

    /* layout: centre the 5 spinners */
    int fw=66,fh=52,fgap=14;
    int total_w=5*fw+4*fgap;
    int fx0=g_cont_x+(g_cont_w-total_w)/2;
    int fy0=g_cont_y+110;

    void draw_spinner(int i,int foc){
        int fx=fx0+i*(fw+fgap);
        uint32_t bdr=foc?C_BORDER_FOCUS:C_BORDER;
        uint32_t bg =foc?C_PANEL:C_INPUT_BG;
        gfx_fill_rect_rounded(fx,fy0,fw,fh,R_INP,bg);
        gfx_draw_rect_rounded(fx,fy0,fw,fh,R_INP,bdr);
        if(foc) gfx_draw_rect_rounded(fx-1,fy0-1,fw+2,fh+2,R_INP+1,C_ACCENT_GLOW);
        char vb[8]; if(i==0) wz_itoa(vals[i],vb); else wz_itoa2(vals[i],vb);
        wz_textc(fx+fw/2,fy0+(fh-wz_glyphh(20))/2,vb,foc?C_ACCENT:C_T1,bg,20);
        /* label */
        gfx_fill_rect(fx,fy0+fh+2,fw,14,C_PANEL);
        wz_textc(fx+fw/2,fy0+fh+4,vlbl[i],C_T3,C_PANEL,11);
        /* up arrow */
        int ax=fx+fw/2;
        uint32_t ac=foc?C_ACCENT:C_BORDER;
        gfx_fill_rect(ax-5,fy0-14,11,1,ac);
        gfx_fill_rect(ax-3,fy0-17,7,1,ac);
        gfx_fill_rect(ax-1,fy0-20,3,1,ac);
        gfx_fill_rect(ax  ,fy0-23,1,1,ac);
        /* down arrow */
        int da=fy0+fh+24;
        gfx_fill_rect(ax-5,da,  11,1,ac);
        gfx_fill_rect(ax-3,da+3, 7,1,ac);
        gfx_fill_rect(ax-1,da+6, 3,1,ac);
        gfx_fill_rect(ax  ,da+9, 1,1,ac);
    }

    gfx_fill_rect(g_cont_x,g_cont_y,g_cont_w,g_cont_h,C_PANEL);
    draw_page_header("Date & Time","Click the arrows to adjust the values.");
    /* colon separator between hour and minute */
    wz_textc(fx0+3*(fw+fgap)-fgap/2,fy0+(fh-wz_glyphh(20))/2,":",C_T2,C_PANEL,20);
    for(int i=0;i<5;i++) draw_spinner(i,i==focus);
    btn_draw(&bnext,hn); btn_draw(&bback,hb);

    for(;;){
        int mx=mouse_get_x(),my=mouse_get_y();

        int cur_btn=(int)(mouse_get_buttons()&1);
        int clicked=cur_btn&&!prev_btn; prev_btn=cur_btn;
        mx=mouse_get_x(); my=mouse_get_y();

        int nhn=btn_hov(&bnext,mx,my),nhb=btn_hov(&bback,mx,my);
        if(nhn!=hn||nhb!=hb){hn=nhn;hb=nhb;btn_draw(&bnext,hn);btn_draw(&bback,hb);}

        if(clicked){
            if(btn_hov(&bnext,mx,my)){
                g_wz_config.year=vals[0];g_wz_config.month=vals[1];g_wz_config.day=vals[2];
                g_wz_config.hour=vals[3];g_wz_config.minute=vals[4]; return 1;
            }
            if(btn_hov(&bback,mx,my)) return 0;
            for(int i=0;i<5;i++){
                int fx=fx0+i*(fw+fgap);
                /* up arrow hit */
                if(mx>=fx&&mx<fx+fw&&my>=fy0-26&&my<fy0){
                    int old=focus;focus=i;if(vals[i]<vmax[i])vals[i]++;
                    if(old!=i) draw_spinner(old,0);
                    draw_spinner(i,1);
                    break;
                }
                /* down arrow hit */
                if(mx>=fx&&mx<fx+fw&&my>=fy0+fh+20&&my<fy0+fh+36){
                    int old=focus;focus=i;if(vals[i]>vmin[i])vals[i]--;
                    if(old!=i) draw_spinner(old,0);
                    draw_spinner(i,1);
                    break;
                }
                /* body click = focus */
                if(mx>=fx&&mx<fx+fw&&my>=fy0&&my<fy0+fh){
                    if(focus!=i){int old=focus;focus=i;draw_spinner(old,0);draw_spinner(i,1);}
                    break;
                }
            }
        }
        int c=kbd_poll();
        if(c!=-1){
            if(c=='\t'){int old=focus;focus=(focus+1)%5;draw_spinner(old,0);draw_spinner(focus,1);}
            else if(c=='\r'||c=='\n'){g_wz_config.year=vals[0];g_wz_config.month=vals[1];g_wz_config.day=vals[2];g_wz_config.hour=vals[3];g_wz_config.minute=vals[4];return 1;}
            else if(c=='+'||c==0x48){if(vals[focus]<vmax[focus])vals[focus]++;draw_spinner(focus,1);}
            else if(c=='-'||c==0x50){if(vals[focus]>vmin[focus])vals[focus]--;draw_spinner(focus,1);}
        }
        taskbar_tick();
        wz_pause();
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
    int hn=0,hb=0,prev_btn=0;

    /* Drain stale keypresses */
    while(kbd_poll()!=-1){}

    sound_dev_t outs[SND_MAX]; int nout=sound_enum_outputs(outs,SND_MAX);
    if(nout<0)nout=0;
    int out_sel=0;
    for(int i=0;i<nout;i++) if(outs[i].is_default){out_sel=i;break;}

    int vol    =sound_get_volume();
    int muted  =sound_get_mute();
    int mic_vol=sound_get_mic_volume();
    int vol_drag=0;

    int lx=g_cont_x+PAD;
    int out_y=g_cont_y+84;
    int vol_y=out_y+nout*SND_ROW_H+32;
    int mic_y=vol_y+56;
    int vbar_w=USE_W-60;

    void draw_snd_row(int i,int s){
        int ry=out_y+i*SND_ROW_H;
        uint32_t bg =s?C_CARD_SEL_BG :C_INPUT_BG;
        uint32_t bdr=s?C_CARD_SEL_BDR:C_BORDER;
        gfx_fill_rect_rounded(lx,ry+2,USE_W,SND_ROW_H-4,R_CARD_SM,bg);
        gfx_draw_rect_rounded(lx,ry+2,USE_W,SND_ROW_H-4,R_CARD_SM,bdr);
        if(s) grad_h(lx,ry+2+(SND_ROW_H-4-22)/2,4,22,C_ACCENT,C_ACCENT2);
        /* volume icon from atlas */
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

    void draw_vol_sec(void){
        gfx_fill_rect(lx,vol_y-20,USE_W,100,C_PANEL);
        wz_text(lx,vol_y-18,"Master Volume",C_T2,C_PANEL,12);
        draw_vol_bar(lx,vol_y,vbar_w,vol,muted);
        char vb[8]; wz_itoa(vol,vb); wz_strcat(vb,"%");
        wz_text(lx+vbar_w+10,vol_y-4,vb,C_T1,C_PANEL,13);
        /* mute toggle */
        int mw=wz_strw(muted?"Muted":"On",12)+20;
        uint32_t mc=muted?C_VOL_MUTE:C_BTN_SEC_BG;
        gfx_fill_rect_rounded(lx+USE_W-mw,vol_y-8,mw,24,R_BADGE,mc);
        wz_textc(lx+USE_W-mw/2,vol_y-8+(24-wz_glyphh(12))/2,
                 muted?"Muted":"On",muted?C_BTN_FG:C_BTN_SEC_FG,mc,12);
        /* mic section with atlas icon */
        gfx_fill_rect(lx,mic_y-20,USE_W,36,C_PANEL);
        wz_icon_at(lx+10, mic_y-10, icon_mic, C_T2, 0xFF000000u);
        wz_text(lx+24,mic_y-18,"Microphone",C_T2,C_PANEL,12);
        draw_vol_bar(lx,mic_y,vbar_w,mic_vol,0);
        char mb[8]; wz_itoa(mic_vol,mb); wz_strcat(mb,"%");
        wz_text(lx+vbar_w+10,mic_y-4,mb,C_T1,C_PANEL,13);
    }

    gfx_fill_rect(g_cont_x,g_cont_y,g_cont_w,g_cont_h,C_PANEL);
    draw_page_header("Sound","Select an audio output and set the volume.");
    wz_text(lx,out_y-18,"Audio Output",C_T2,C_PANEL,12);
    for(int i=0;i<nout;i++) draw_snd_row(i,i==out_sel);
    draw_vol_sec();
    btn_draw(&bnext,hn); btn_draw(&bback,hb);

    for(;;){
        int mx=mouse_get_x(),my=mouse_get_y();

        int cur_btn=(int)(mouse_get_buttons()&1);
        int clicked=cur_btn&&!prev_btn; prev_btn=cur_btn;
        mx=mouse_get_x(); my=mouse_get_y();

        int nhn=btn_hov(&bnext,mx,my),nhb=btn_hov(&bback,mx,my);
        if(nhn!=hn||nhb!=hb){hn=nhn;hb=nhb;btn_draw(&bnext,hn);btn_draw(&bback,hb);}

        /* volume drag */
        if(vol_drag&&cur_btn){
            int nv=(mx-lx)*100/vbar_w;
            if(nv<0) nv=0;
            if(nv>100) nv=100;
            if(nv!=vol){vol=nv;sound_set_volume(vol);draw_vol_sec();}
        }
        if(!cur_btn) vol_drag=0;

        if(clicked){
            if(btn_hov(&bnext,mx,my)){g_wz_config.sound_vol=vol;g_wz_config.sound_mute=muted;return 1;}
            if(btn_hov(&bback,mx,my)) return 0;
            for(int i=0;i<nout;i++){
                int ry=out_y+i*SND_ROW_H;
                if(mx>=lx&&mx<lx+USE_W&&my>=ry&&my<ry+SND_ROW_H){
                    if(i!=out_sel){int old=out_sel;out_sel=i;draw_snd_row(old,0);draw_snd_row(i,1);sound_set_output(outs[i].id);}
                    break;
                }
            }
            /* vol bar click */
            if(mx>=lx&&mx<lx+vbar_w&&my>=vol_y-8&&my<vol_y+20){
                int nv=(mx-lx)*100/vbar_w;
                if(nv<0) nv=0;
                if(nv>100) nv=100;
                vol=nv;vol_drag=1;sound_set_volume(vol);draw_vol_sec();
            }
            /* mute toggle */
            int mw=wz_strw(muted?"Muted":"On",12)+20;
            if(mx>=lx+USE_W-mw&&mx<lx+USE_W&&my>=vol_y-8&&my<vol_y+16){
                muted=!muted;sound_set_mute(muted);draw_vol_sec();
            }
            /* mic click */
            if(mx>=lx&&mx<lx+vbar_w&&my>=mic_y-8&&my<mic_y+20){
                int nv=(mx-lx)*100/vbar_w;
                if(nv<0) nv=0;
                if(nv>100) nv=100;
                mic_vol=nv;sound_set_mic_volume(mic_vol);draw_vol_sec();
            }
        }
        int c=kbd_poll();
        if(c!=-1){
            if(c=='\r'||c=='\n'){g_wz_config.sound_vol=vol;g_wz_config.sound_mute=muted;return 1;}
            else if(c=='+'||c==0x48){if(vol<100){vol+=5;sound_set_volume(vol);draw_vol_sec();}}
            else if(c=='-'||c==0x50){if(vol>0) {vol-=5;sound_set_volume(vol);draw_vol_sec();}}
            else if(c=='m'||c=='M'){muted=!muted;sound_set_mute(muted);draw_vol_sec();}
        }
        taskbar_tick();
        wz_pause();
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * PAGE 5 — Done  (summary card)
 * ═══════════════════════════════════════════════════════════════════════════ */
static int page_done(void){
    int sbw=wz_strw("Start OcarinaOs",13)+40;
    btn_t bstart={{BTN_NEXT_X-(sbw-BTN_NEXT_W),BTN_NEXT_Y,sbw,BTN_H},
                   "Start OcarinaOs",1};
    btn_t bback ={{BTN_BACK_X,BTN_BACK_Y,BTN_BACK_W,BTN_H},"< Back",0};
    int hs=0,hb=0,prev_btn=0;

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
    wz_textc(cx,iy+70,"All set!",C_T1,C_PANEL,20);
    wz_textc(cx,iy+96,"OcarinaOs is ready to start.",C_T2,C_PANEL,13);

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

        int nhs=btn_hov(&bstart,mx,my),nhb=btn_hov(&bback,mx,my);
        if(nhs!=hs||nhb!=hb){hs=nhs;hb=nhb;btn_draw(&bstart,hs);btn_draw(&bback,hb);}

        if(clicked){
            if(btn_hov(&bstart,mx,my)){g_wz_config.completed=1;return 1;}
            if(btn_hov(&bback,mx,my))  return 0;
        }
        int c=kbd_poll();
        if(c=='\r'||c=='\n'){g_wz_config.completed=1;return 1;}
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
    (void)x;(void)y;(void)w;(void)h;  /* ignored — full above-bar repaint */

    draw_sidebar(g_current_page);
    gfx_fill_rect(g_cont_x, g_cont_y, g_cont_w, g_cont_h, C_PANEL);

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

    int page=0;
    while(page<NUM_PAGES){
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
            case 1: dir=page_account();  break;
            case 2: dir=page_keyboard(); break;
            case 3: dir=page_datetime(); break;
            case 4: dir=page_sound();    break;
            case 5: dir=page_done();     break;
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