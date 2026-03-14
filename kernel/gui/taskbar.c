/*
 * kernel/desktop/taskbar.c — OcarinaOs System Taskbar  (v3)
 *
 * Changes from v2
 * ───────────────
 *   + Font switched from PSF2 bitmap → font_atlas (anti-aliased TTF)
 *     matching the wizard's font_atlas_draw_str() calls exactly
 *   + TB_FONT_SM (12 px) for brand label, tray KBD badge, popup body
 *   + TB_FONT_LG (14 px) for popup titles, row text
 *   + TB_FONT_CK (16 px) for clock time display
 *   + TB_FONT_DATE (11 px) for clock date line
 *   + All transparent text drawn with bg=0xFF000000 so it alpha-blends
 *     correctly over the dark taskbar background
 *
 * Tray layout (right side, left-to-right):
 *   [bell]  |  [mic] [KBD]  |  [lan] [wifi] [bt]  |  [vol]  |  [HH:MM / date]
 */

#include "taskbar.h"
#include "../../hal/font_atlas.h"
#include "../../hal/fb.h"
#include "../../hal/gfx.h"
#include "../../hal/serial.h"
#include "../../hal/kbd.h"
#include "../../hal/kbd_layout.h"
#include "../../hal/mouse.h"
#include "../../hal/wifi.h"
#include "../../hal/bluetooth.h"
#include "../../hal/lan.h"
#include "../../hal/sound.h"
#include "assets/tray_icons.h"   /* pre-rasterized Material Design icon masks — include/assets/tray_icons.h */
#include <stdint.h>

/* ═══════════════════════════════════════════════════════════════════════════
 * Colour palette — modern frosted-glass dark design  (v3)
 *
 * Taskbar:  deep-space strip, pill hover/active, gradient dot
 * Popups:   dark frosted panels, light text, sky-400 accent
 * ═══════════════════════════════════════════════════════════════════════════ */

/* ── Taskbar strip ───────────────────────────────────────────────────────── */
#define TB_BG           0x0A0F1A   /* deep-space black                        */
#define TB_TOP_LINE     0x1E2D45   /* subtle 1 px top border                  */
#define TB_BRAND        0x3D5068   /* "OcarinaOs" label — muted steel          */
#define TB_SEP          0x182438   /* hairline separator                       */

/* ── Tray icon states ────────────────────────────────────────────────────── */
#define IC_FG           0x5A7290   /* default icon — steel-blue               */
#define IC_FG_HOV       0xB0C4D8   /* hovered — bright slate                  */
#define IC_FG_ACT       0x38BDF8   /* active/connected — sky-400              */
#define IC_BG_HOV       0x1A2840   /* hover pill — navy                       */
#define IC_BG_OPEN      0x0C2236   /* open popup — deeper navy                */
#define IC_DOT_ON       0x34D399   /* emerald-400 — connected                 */
#define IC_DOT_OFF      0x1A2638   /* dim — not connected                     */
#define IC_DOT_RING     0x0A0F1A   /* ring colour matches taskbar bg           */

/* ── Clock ──────────────────────────────────────────────────────────────── */
#define CK_TIME         0xCDD6E0   /* HH:MM — cool white                      */
#define CK_DATE         0x4A6278   /* date — muted steel                      */

/* ── Popup panel (light, matches HTML reference) ─────────────────────────── */
#define POP_SHADOW      0x00000026 /* not renderable — use offset rect         */
#define POP_BG          0xF8FAFC   /* --panel / white                          */
#define POP_BG2         0xF1F5F9   /* --input-bg / header band                 */
#define POP_BDR         0xE2E8F0   /* --bdr                                    */
#define POP_HDR_TXT     0x0F172A   /* --t1                                     */
#define POP_SEP         0xE2E8F0
#define POP_TXT         0x0F172A   /* --t1                                     */
#define POP_TXT_DIM     0x475569   /* --t2                                     */
#define POP_TXT_HINT    0x94A3B8   /* --t3                                     */

/* ── Popup rows ─────────────────────────────────────────────────────────── */
#define POP_ROW_HOV     0xF8FAFC
#define POP_ROW_SEL     0xEFF8FF   /* subtle sky tint for selected row         */
#define POP_ROW_SEL_L   0x0EA5E9   /* left accent / selected text colour       */

/* ── Popup buttons ───────────────────────────────────────────────────────── */
#define POP_BTN_P       0x0EA5E9   /* sky-500 primary                          */
#define POP_BTN_P_H     0x0284C7   /* sky-600 hovered                          */
#define POP_BTN_P_FG    0xFFFFFF
#define POP_BTN_S_BG    0xF8FAFC
#define POP_BTN_S_BDR   0xE2E8F0
#define POP_BTN_S_FG    0x475569

/* ── Popup inputs ────────────────────────────────────────────────────────── */
#define POP_INP_BG      0xFFFFFF
#define POP_INP_BDR     0xCBD5E1
#define POP_INP_FOC     0x0EA5E9
#define POP_INP_GLOW    0xBAE6FD

/* ── Status colours ─────────────────────────────────────────────────────── */
#define COL_OK          0x10B981   /* emerald-500                              */
#define COL_OK_BG       0xD1FAE5   /* emerald-100                              */
#define COL_OK_DK       0x065F46   /* emerald-900                              */
#define COL_ERR         0xF43F5E   /* rose-500                                 */
#define COL_BLUE        0x6366F1   /* indigo-500 (BT paired icon)              */
#define COL_BLUE_BG     0xEEF2FF   /* indigo-50                                */

/* ── Wi-Fi signal bars ───────────────────────────────────────────────────── */
#define SIG_ON          0x0EA5E9
#define SIG_OFF         0xCBD5E1

/* ── Volume bar ─────────────────────────────────────────────────────────── */
#define VOL_FILL        0x0EA5E9
#define VOL_EMPTY       0xE2E8F0
#define VOL_MUTE_FG     0xF43F5E

/* ═══════════════════════════════════════════════════════════════════════════
 * Geometry
 * ═══════════════════════════════════════════════════════════════════════════ */
#define IC_W        40    /* icon cell width  */
#define IC_H        40    /* icon cell height */
#define IC_R         8    /* hover rect corner radius */
#define DOT_R        3    /* status dot radius */
#define SEP_H       22    /* separator height */
#define CLOCK_W     96    /* clock block width — fits 16px HH:MM + 11px date */

#define POP_R       14    /* popup panel corner radius */
#define POP_W      320    /* standard popup width */
#define POP_HDR_H   46    /* popup header height */
#define POP_PAD     12    /* popup body padding */
#define POP_GAP      8    /* gap between popup bottom edge and taskbar top */
#define POP_CLOSE   22    /* close button size */
#define POP_ROW_H   42
#define KBD_POP_W  220
#define SND_POP_W  320

static int g_sw, g_sh;
#define TB_Y  (g_sh - TASKBAR_H)

/* ═══════════════════════════════════════════════════════════════════════════
 * String helpers (no libc)
 * ═══════════════════════════════════════════════════════════════════════════ */
static int  tb_slen(const char *s){ int n=0;while(s[n])n++;return n; }
static void tb_scopy(char *d,const char *s,int max){
    int i=0;while(i<max-1&&s[i]){d[i]=s[i];i++;}d[i]=0;
}
static int  tb_streq(const char *a,const char *b){
    while(*a&&*b){if(*a!=*b)return 0;a++;b++;}return *a==*b;
}
static void tb_itoa(int v,char *b){
    if(!v){b[0]='0';b[1]=0;return;}
    int n=(v<0);if(n)v=-v;int i=0;char t[12];
    while(v){t[i++]='0'+v%10;v/=10;}
    int j=0;if(n)b[j++]='-';
    for(int k=i-1;k>=0;k--){ b[j++]=t[k]; } b[j]=0;
}
static void tb_itoa2(int v,char *b){b[0]='0'+(v/10)%10;b[1]='0'+v%10;b[2]=0;}

/* ── Font sizes used by the taskbar ────────────────────────────────────── */
#define TB_FONT_SM    12   /* brand label, kbd badge, popup body text        */
#define TB_FONT_MD    13   /* popup titles, row names, button labels         */
#define TB_FONT_LG    14   /* popup header title, section labels             */
#define TB_FONT_CK    16   /* clock HH:MM                                    */
#define TB_FONT_DATE  11   /* clock date line                                */

/* ── font_atlas wrappers ────────────────────────────────────────────────── */
/* ts/tsc/tsw/tgh use TB_FONT_MD as the default "body" size throughout
 * popup content — same role as psf_puts(scale=1) had before.              */

/* Draw string at (x,y), opaque bg */
static void ts(int x,int y,const char *s,uint32_t fg,uint32_t bg){
    font_atlas_draw_str(x,y,s,fg,bg,TB_FONT_MD);
}
/* Draw string with transparent bg — blends over whatever is there */
static void ts_t(int x,int y,const char *s,uint32_t fg)
    __attribute__((unused));
static void ts_t(int x,int y,const char *s,uint32_t fg){
    font_atlas_draw_str(x,y,s,fg,0xFF000000u,TB_FONT_MD);
}
/* Centre-align: x is the centre pixel */
static void tsc(int cx,int y,const char *s,uint32_t fg,uint32_t bg){
    int x = cx - font_atlas_str_w(s,TB_FONT_MD)/2;
    font_atlas_draw_str(x,y,s,fg,bg,TB_FONT_MD);
}
/* String pixel width at body size */
static int tsw(const char *s){ return font_atlas_str_w(s,TB_FONT_MD); }
/* Glyph height at body size */
static int tgh(void){ return font_atlas_glyph_h(TB_FONT_MD); }

/* ═══════════════════════════════════════════════════════════════════════════
 * Tray icon atlas — pre-rasterized Material Design SVG paths
 *
 * Each icon is a TRAY_ICON_SIZE×TRAY_ICON_SIZE uint8_t alpha mask baked
 * from the exact SVG paths used in the HTML reference.
 * tray_icon_draw() blits a mask onto the framebuffer with per-pixel alpha
 * blend identical to font_atlas_draw_str().
 * ═══════════════════════════════════════════════════════════════════════════ */

/*
 * tray_icon_draw — blit a TRAY_ICON_SIZE×TRAY_ICON_SIZE alpha mask at (x,y).
 * fg  = icon colour  (0xRRGGBB)
 * bg  = background   (0xRRGGBB, or 0xFF000000 for transparent/blend-over-fb)
 */
static void tray_icon_draw(int x, int y,
                            const uint8_t *mask,
                            uint32_t fg, uint32_t bg)
{
    int sw = (int)fb_get_width();
    int sh = (int)fb_get_height();
    if(!mask || sw==0 || sh==0) return;

    uint32_t *fb = (uint32_t *)fb_get_base();
    int pitch    = sw;
    int transp   = (bg == 0xFF000000u);

    int fg_r=(int)((fg>>16)&0xFF), fg_g=(int)((fg>>8)&0xFF), fg_b=(int)(fg&0xFF);
    int bg_r=(int)((bg>>16)&0xFF), bg_g=(int)((bg>>8)&0xFF), bg_b=(int)(bg&0xFF);

    for(int row=0; row<TRAY_ICON_SIZE; row++){
        int py = y + row;
        if((unsigned)py >= (unsigned)sh) continue;
        for(int col=0; col<TRAY_ICON_SIZE; col++){
            int px = x + col;
            if((unsigned)px >= (unsigned)sw) continue;
            uint32_t a = mask[row*TRAY_ICON_SIZE + col];
            if(a == 0){
                if(!transp) fb[py*pitch+px] = bg;
                continue;
            }
            if(a >= 254){ fb[py*pitch+px] = fg; continue; }
            int dr,dg2,db2;
            if(transp){
                uint32_t dst=fb[py*pitch+px];
                dr=(int)((dst>>16)&0xFF); dg2=(int)((dst>>8)&0xFF); db2=(int)(dst&0xFF);
            } else { dr=bg_r; dg2=bg_g; db2=bg_b; }
            fb[py*pitch+px]=(uint32_t)(
                ((fg_r*(int)a + dr *(255-(int)a))>>8)<<16 |
                ((fg_g*(int)a + dg2*(255-(int)a))>>8)<<8  |
                ((fg_b*(int)a + db2*(255-(int)a))>>8));
        }
    }
}

/* Convenience: draw icon centred at (cx,cy) with transparent bg */
static void icon_at(int cx, int cy, const uint8_t *mask, uint32_t fg){
    tray_icon_draw(cx - TRAY_ICON_SIZE/2,
                   cy - TRAY_ICON_SIZE/2,
                   mask, fg, 0xFF000000u);
}

/* ie/ip: primitive helpers used in popup draw functions */
static void ie(int x,int y,int rx,int ry,uint32_t c){ gfx_fill_ellipse(x,y,rx,ry,c); }
static void ip(int x,int y,int w, int h, uint32_t c){ gfx_fill_rect(x,y,w,h,c); }

/* Lock icon (Wi-Fi popup) */
static void draw_lock(int x,int y,uint32_t c){
    gfx_fill_rect(x+2,y,  6,1,c); gfx_fill_rect(x+1,y+1,8,1,c);
    gfx_fill_rect(x,  y+2,2,4,c); gfx_fill_rect(x+8,y+2,2,4,c);
    gfx_fill_rect(x,  y+6,10,7,c);
    gfx_fill_ellipse(x+5,y+9,2,2,0x0E1825); gfx_fill_rect(x+4,y+10,3,3,0x0E1825);
}

/* Signal strength bars (Wi-Fi popup rows) */
static void draw_sig_bars(int ox,int oy,int strength){
    static const int bh[4]={4,7,11,15};
    for(int i=0;i<4;i++){
        uint32_t c=(i<strength)?SIG_ON:SIG_OFF;
        gfx_fill_rect(ox+i*5,oy+(15-bh[i]),3,bh[i],c);
    }
}


/* ═══════════════════════════════════════════════════════════════════════════
 * Tray icon state
 * ═══════════════════════════════════════════════════════════════════════════ */
typedef struct { int x,y,w,h; } rect_t;
static int rect_hit(const rect_t *r,int mx,int my){
    return mx>=r->x&&mx<r->x+r->w&&my>=r->y&&my<r->y+r->h;
}

typedef struct {
    rect_t rect;
    int connected;
    int hovered;
} tray_icon_t;

static tray_icon_t g_icons[TRAY_COUNT];

/* ═══════════════════════════════════════════════════════════════════════════
 * Popup state
 * ═══════════════════════════════════════════════════════════════════════════ */
typedef enum {
    POP_NONE=-1,
    POP_NOTIF, POP_SOUND, POP_KBD, POP_LAN, POP_WIFI, POP_BT,
} pop_id_t;

static pop_id_t g_popup = POP_NONE;
static rect_t   g_prect;

/* Wi-Fi */
#define WIFI_MAX 8
static wifi_net_t g_wnets[WIFI_MAX];
static int g_wcnt=0, g_wsel=-1;
static char g_wpw[64]; static int g_wpwlen=0;
static int g_wpw_foc=0, g_wconn_ok=0, g_wconn_fail=0;

/* Bluetooth */
#define BT_MAX 8
static bt_dev_t g_bdevs[BT_MAX]; static int g_bcnt=0;

/* LAN */
static lan_adapter_t g_ladapter; static int g_lhas=0;
static lan_ip_mode_t g_lmode=LAN_IP_DHCP;
static int g_lcfg=0, g_lffoc=0;
static char g_lf[5][16]; static int g_lflen[5];

/* Sound */
#define OUT_MAX 4
#define IN_MAX  2
static sound_dev_t g_outs[OUT_MAX], g_ins[IN_MAX];
static int g_ocnt=0, g_icnt=0, g_osel=0;
static int g_vol=75, g_muted=0, g_micvol=60;
static int g_vdrag=0;

/* Clock */
static int g_ch=12, g_cm=0, g_cd=14, g_cmo=3, g_cy=2026;

/* ═══════════════════════════════════════════════════════════════════════════
 * Repaint callback — registered by the wizard/desktop so the taskbar can
 * restore the area underneath a popup when it closes or resizes.
 *
 * Signature: void cb(int x, int y, int w, int h)
 * Called with the bounding rect (with a small margin) that was covered by
 * the popup.  The callback should redraw whatever lives in that region
 * (wizard page, desktop wallpaper, etc.).
 * ═══════════════════════════════════════════════════════════════════════════ */
typedef void (*tb_repaint_fn)(int x, int y, int w, int h);
static tb_repaint_fn g_repaint_cb = 0;

/* ═══════════════════════════════════════════════════════════════════════════
 * Layout icon positions
 * ═══════════════════════════════════════════════════════════════════════════ */
static void layout_icons(void){
    int iy = TB_Y + (TASKBAR_H - IC_H)/2;
    int rx = g_sw - CLOCK_W - 6;

    g_icons[TRAY_CLOCK].rect = (rect_t){g_sw-CLOCK_W, TB_Y, CLOCK_W, TASKBAR_H};

    /* vol */
    rx -= IC_W; g_icons[TRAY_VOL].rect  = (rect_t){rx,iy,IC_W,IC_H}; rx -= 8;
    /* sep */

    /* bt, wifi, lan */
    rx -= IC_W; g_icons[TRAY_BT].rect   = (rect_t){rx,iy,IC_W,IC_H};
    rx -= IC_W; g_icons[TRAY_WIFI].rect = (rect_t){rx,iy,IC_W,IC_H};
    rx -= IC_W; g_icons[TRAY_LAN].rect  = (rect_t){rx,iy,IC_W,IC_H};
    rx -= 8;    /* sep */

    /* kbd badge (variable width — reserve IC_W*2 for text) */
    rx -= IC_W; g_icons[TRAY_KBD].rect  = (rect_t){rx,iy,IC_W,IC_H};
    rx -= IC_W; g_icons[TRAY_MIC].rect  = (rect_t){rx,iy,IC_W,IC_H};
    rx -= 8;    /* sep */
    rx -= IC_W; g_icons[TRAY_NOTIF].rect= (rect_t){rx,iy,IC_W,IC_H};
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Draw a single tray icon cell
 * ═══════════════════════════════════════════════════════════════════════════ */
static int icon_is_open(int id){
    return g_popup!=POP_NONE&&
      ((id==TRAY_NOTIF&&g_popup==POP_NOTIF)||
       (id==TRAY_MIC  &&g_popup==POP_SOUND)||
       (id==TRAY_VOL  &&g_popup==POP_SOUND)||
       (id==TRAY_KBD  &&g_popup==POP_KBD) ||
       (id==TRAY_LAN  &&g_popup==POP_LAN) ||
       (id==TRAY_WIFI &&g_popup==POP_WIFI)||
       (id==TRAY_BT   &&g_popup==POP_BT));
}

static void draw_tray_icon(int id){
    const rect_t *r = &g_icons[id].rect;
    int open = icon_is_open(id);
    uint32_t bg = open ? IC_BG_OPEN
                : g_icons[id].hovered ? IC_BG_HOV : TB_BG;
    uint32_t fg = open               ? IC_FG_ACT
                : g_icons[id].connected ? IC_FG_ACT
                : g_icons[id].hovered   ? IC_FG_HOV : IC_FG;

    gfx_fill_rect_rounded(r->x, r->y, r->w, r->h, IC_R, bg);

    int cx = r->x + r->w/2;
    int cy = r->y + r->h/2 - 1;

    switch(id){
    case TRAY_NOTIF: icon_at(cx,cy,icon_bell,fg); break;
    case TRAY_MIC:   icon_at(cx,cy,icon_mic, fg); break;
    case TRAY_KBD: {
        const char *lid = kbd_active_layout ? kbd_active_layout->id : "us";
        char buf[4];
        buf[0] = lid[0] & ~0x20;
        buf[1] = lid[1] ? (lid[1] & ~0x20) : 0;
        buf[2] = 0;
        int tw = font_atlas_str_w(buf, TB_FONT_SM);
        int th = font_atlas_glyph_h(TB_FONT_SM);
        font_atlas_draw_str(cx-tw/2, cy-th/2, buf, fg, 0xFF000000u, TB_FONT_SM);
        return; /* no status dot for kbd */
    }
    case TRAY_LAN:  icon_at(cx,cy,icon_lan,fg); break;
    case TRAY_WIFI: {
        /* Use full icon when connected, dim (draw with IC_DOT_OFF colour) when not */
        int connected = (wifi_status()==WIFI_CONNECTED);
        icon_at(cx,cy,icon_wifi, connected ? fg : IC_DOT_OFF);
        break;
    }
    case TRAY_BT:   icon_at(cx,cy,icon_bt, fg); break;
    case TRAY_VOL: {
        int lv = g_muted?0 : g_vol>60?3 : g_vol>20?2 : g_vol>0?1 : 0;
        const uint8_t *vmask = (lv==0) ? icon_vol_mute :
                               (lv<=1) ? icon_vol_low  : icon_vol_high;
        icon_at(cx,cy,vmask,fg);
        break;
    }
    default: break;
    }

    /* Status dot — emerald with contrasting ring punched through bg */
    int ddx = r->x + r->w - 8;
    int ddy = r->y + r->h - 8;
    uint32_t dot = g_icons[id].connected ? IC_DOT_ON : IC_DOT_OFF;
    ie(ddx, ddy, DOT_R+2, DOT_R+2, IC_DOT_RING);   /* ring = taskbar bg */
    ie(ddx, ddy, DOT_R,   DOT_R,   dot);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Taskbar base strip + clock
 * ═══════════════════════════════════════════════════════════════════════════ */
static void draw_taskbar_base(void){
    /* Base fill */
    gfx_fill_rect(0, TB_Y, g_sw, TASKBAR_H, TB_BG);

    /* Top border: 2 px — first pixel slightly lighter for depth illusion */
    gfx_fill_rect(0, TB_Y,   g_sw, 1, 0x243348);
    gfx_fill_rect(0, TB_Y+1, g_sw, 1, TB_TOP_LINE);

    /* Brand: small sky-400 accent square + label in 12px */
    int bfh = font_atlas_glyph_h(TB_FONT_SM);
    int bly = TB_Y + (TASKBAR_H - bfh) / 2;
    gfx_fill_rect_rounded(12, bly - 1, 6, bfh + 2, 2, 0x0284C7);
    font_atlas_draw_str(22, bly, "OcarinaOs", TB_BRAND, TB_BG, TB_FONT_SM);

    /* Hairline separators — 1 px, very dim */
    int shy = TB_Y + (TASKBAR_H - SEP_H) / 2;
    gfx_fill_rect(g_icons[TRAY_NOTIF].rect.x - 7, shy, 1, SEP_H, TB_SEP);
    int smid = (g_icons[TRAY_KBD].rect.x + IC_W + g_icons[TRAY_LAN].rect.x) / 2;
    gfx_fill_rect(smid, shy, 1, SEP_H, TB_SEP);
    gfx_fill_rect(g_icons[TRAY_VOL].rect.x - 5, shy, 1, SEP_H, TB_SEP);
    gfx_fill_rect(g_sw - CLOCK_W - 5, shy, 1, SEP_H, TB_SEP);
}

static void draw_clock(void){
    int cx = g_sw - CLOCK_W/2;

    /* Erase clock region */
    gfx_fill_rect(g_sw - CLOCK_W, TB_Y, CLOCK_W, TASKBAR_H, TB_BG);

    /* ── HH:MM in TB_FONT_CK (16px) — large, bright ─────────────────── */
    char tbuf[6];
    tb_itoa2(g_ch,tbuf); tbuf[2]=':'; tb_itoa2(g_cm,tbuf+3); tbuf[5]=0;
    {
        int tw = font_atlas_str_w(tbuf, TB_FONT_CK);
        int th = font_atlas_glyph_h(TB_FONT_CK);
        int tx = cx - tw/2;
        int ty = TB_Y + (TASKBAR_H/2 - th)/2;   /* upper half of bar */
        font_atlas_draw_str(tx, ty, tbuf, CK_TIME, TB_BG, TB_FONT_CK);
    }

    /* ── DD.MM.YYYY in TB_FONT_DATE (11px) — dim, below time ────────── */
    char dbuf[12];
    char dy2[4], dm2[4], dY2[8];
    tb_itoa2(g_cd,dy2); tb_itoa2(g_cmo,dm2); tb_itoa(g_cy,dY2);
    int i=0;
    for(int k=0;dy2[k];k++) dbuf[i++]=dy2[k];
    dbuf[i++]='.';
    for(int k=0;dm2[k];k++) dbuf[i++]=dm2[k];
    dbuf[i++]='.';
    for(int k=0;dY2[k];k++) dbuf[i++]=dY2[k];
    dbuf[i]=0;
    {
        int dw = font_atlas_str_w(dbuf, TB_FONT_DATE);
        int dh = font_atlas_glyph_h(TB_FONT_DATE);
        int dx = cx - dw/2;
        int dy = TB_Y + TASKBAR_H/2 + (TASKBAR_H/2 - dh)/2;  /* lower half */
        font_atlas_draw_str(dx, dy, dbuf, CK_DATE, TB_BG, TB_FONT_DATE);
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Popup shell helpers
 * ═══════════════════════════════════════════════════════════════════════════ */
static void popup_open_rect(int icon_id, int pw, int ph){
    const rect_t *ir = &g_icons[icon_id].rect;
    int px = ir->x + IC_W - pw;
    if(px < 4) px = 4;
    if(px+pw > g_sw-4) px = g_sw-pw-4;
    int py = TB_Y - POP_GAP - ph;
    g_prect = (rect_t){px, py, pw, ph};
}

static void popup_shell(const char *title){
    int x=g_prect.x,y=g_prect.y,w=g_prect.w,h=g_prect.h;
    /* Soft shadow — two offset rects */
    gfx_fill_rect_rounded(x+3,y+5,w,h,POP_R,0xD0D8E4);
    gfx_fill_rect_rounded(x+1,y+2,w,h,POP_R,0xE2E8F0);
    /* Panel body */
    gfx_fill_rect_rounded(x,y,w,h,POP_R,POP_BG);
    gfx_draw_rect_rounded(x,y,w,h,POP_R,POP_BDR);
    /* Header band */
    gfx_fill_rect(x+1,y+1,w-2,POP_HDR_H-1,POP_BG2);
    /* Accent left bar — sky-400, matches HTML .pop-hd-icon bg */
    gfx_fill_rect_rounded(x,y,3,POP_HDR_H,2,0x0EA5E9);
    /* Header icon area — small rounded square like HTML .pop-hd-icon */
    int ico_x=x+10, ico_y=y+(POP_HDR_H-22)/2;
    gfx_fill_rect_rounded(ico_x,ico_y,22,22,6,0xE0F2FE);  /* sky-100 */
    gfx_draw_rect_rounded(ico_x,ico_y,22,22,6,0xBAE6FD);  /* sky-200 */
    /* Header bottom separator */
    gfx_fill_rect(x,y+POP_HDR_H,w,1,POP_SEP);
    /* Title */
    {
        int th=font_atlas_glyph_h(TB_FONT_LG);
        font_atlas_draw_str(x+38, y+(POP_HDR_H-th)/2,
                            title, POP_HDR_TXT, POP_BG2, TB_FONT_LG);
    }
    /* Close button — matches HTML .pop-close */
    int cbx=x+w-POP_CLOSE-8, cby=y+(POP_HDR_H-POP_CLOSE)/2;
    gfx_fill_rect_rounded(cbx,cby,POP_CLOSE,POP_CLOSE,POP_CLOSE/2,POP_BDR);
    {
        int th=font_atlas_glyph_h(TB_FONT_SM);
        int tw=font_atlas_str_w("x",TB_FONT_SM);
        font_atlas_draw_str(cbx+(POP_CLOSE-tw)/2,cby+(POP_CLOSE-th)/2,
                            "x",POP_TXT_DIM,POP_BDR,TB_FONT_SM);
    }
}

/* Draw the popup header icon using an atlas mask — call after popup_shell */
static void popup_header_icon(const uint8_t *mask){
    int ico_x=g_prect.x+10, ico_y=g_prect.y+(POP_HDR_H-22)/2;
    /* Centre the 20×20 icon inside the 22×22 square */
    icon_at(ico_x+11, ico_y+11, mask, 0x0EA5E9);
}

static void psep(int y){ gfx_fill_rect(g_prect.x,y,g_prect.w,1,POP_SEP); }

static void pbtn(int x,int y,int w,int h,const char *txt,int primary,int hov){
    uint32_t bg = primary?(hov?POP_BTN_P_H:POP_BTN_P):(hov?POP_BDR:POP_BTN_S_BG);
    uint32_t fg = primary?POP_BTN_P_FG:POP_BTN_S_FG;
    gfx_fill_rect_rounded(x,y,w,h,7,bg);
    if(!primary) gfx_draw_rect_rounded(x,y,w,h,7,POP_BTN_S_BDR);
    if(primary&&!hov) gfx_fill_rect(x+7,y+1,w-14,1,0x38BDF8);
    tsc(x+w/2, y+(h-tgh())/2, txt, fg, bg);
}

static void pinput(int x,int y,int w,int h,
                   const char *txt,const char *ph,int foc,int pw){
    uint32_t bdr=foc?POP_INP_FOC:POP_INP_BDR;
    gfx_fill_rect_rounded(x,y,w,h,6,POP_INP_BG);
    gfx_draw_rect_rounded(x,y,w,h,6,bdr);
    if(foc) gfx_draw_rect_rounded(x+1,y+1,w-2,h-2,5,POP_INP_GLOW);
    int ty=y+(h-tgh())/2, tx=x+9;
    int len=tb_slen(txt);
    if(len==0&&!foc){
        ts(tx,ty,ph,POP_TXT_HINT,POP_INP_BG);
    } else if(pw){
        for(int i=0;i<len;i++) ie(tx+i*10+5,ty+4,3,3,POP_TXT);
        if(foc) ip(tx+len*10,ty-1,2,tgh()+2,POP_INP_FOC);
    } else {
        ts(tx,ty,txt,POP_TXT,POP_INP_BG);
        if(foc) ip(tx+tsw(txt)+2,ty-1,2,tgh()+2,POP_INP_FOC);
    }
}

static void pop_input_feed(char *buf,int *len,int max,int c){
    if(c==0x08||c==0x7F){if(*len>0){(*len)--;buf[*len]=0;}}
    else if(c>=0x20&&c<0x7F&&*len<max-1){buf[(*len)++]=(char)c;buf[*len]=0;}
}

static void pgradbtn(int x, int y, int w, int h, const char *txt); /* forward decl */

static void pbadge(int x, int y, const char *txt, uint32_t bg, uint32_t fg) {
    int bw = tsw(txt) + 10, bh = tgh() + 6;
    gfx_fill_rect_rounded(x, y, bw, bh, 4, bg);
    ts(x + 5, y + 3, txt, fg, bg);
}

static void prow_bg(int y,int h,int sel) __attribute__((unused));
static void prow_bg(int y,int h,int sel){
    int x=g_prect.x+1, w=g_prect.w-2;
    gfx_fill_rect(x,y,w,h, sel?POP_ROW_SEL:POP_BG);
    if(sel) ip(x,y+(h-22)/2,3,22,POP_ROW_SEL_L);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * POPUP: Notifications
 * ═══════════════════════════════════════════════════════════════════════════ */
static void draw_popup_notif(void){
    popup_open_rect(TRAY_NOTIF, POP_W, POP_HDR_H+90);
    popup_shell("Notifications");
    popup_header_icon(icon_bell);
    int cy=g_prect.y+POP_HDR_H+32;
    /* Empty state */
    tsc(g_prect.x+POP_W/2, cy, "No new notifications.", POP_TXT_HINT, POP_BG);
    {
        int tw=font_atlas_str_w("OcarinaOs started successfully.",TB_FONT_SM);
        font_atlas_draw_str(g_prect.x+(POP_W-tw)/2, cy+tgh()+10,
                            "OcarinaOs started successfully.",
                            POP_TXT_HINT, POP_BG, TB_FONT_SM);
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * POPUP: Wi-Fi
 * ═══════════════════════════════════════════════════════════════════════════ */
#define WR_H  44
#define WPW_H 36
#define WBT_H 36

static int wpop_h(void){
    int h=POP_HDR_H+8+g_wcnt*WR_H;
    if(g_wsel>=0&&g_wnets[g_wsel].secured) h+=WPW_H+14;
    h+=WBT_H+14; if(h<POP_HDR_H+80)h=POP_HDR_H+80;
    return h;
}

static void draw_popup_wifi(void){
    popup_open_rect(TRAY_WIFI, POP_W, wpop_h());
    popup_shell("Wi-Fi Networks");
    popup_header_icon(icon_wifi);
    int px=g_prect.x, ry=g_prect.y+POP_HDR_H+8;

    if(g_wcnt==0){
        int th=font_atlas_glyph_h(TB_FONT_MD);
        font_atlas_draw_str(px+POP_PAD, ry+14,
                            "No networks found.", POP_TXT_HINT, POP_BG, TB_FONT_MD);
        goto draw_buttons;
    }

    for(int i=0;i<g_wcnt;i++){
        int sel=(i==g_wsel);
        /* Row background — rounded pill on selected, plain on rest */
        if(sel){
            gfx_fill_rect_rounded(px+4,ry+2,POP_W-8,WR_H-4,8,POP_ROW_SEL);
        } else {
            gfx_fill_rect(px+1,ry,POP_W-2,WR_H,POP_BG);
        }
        /* Signal bars */
        draw_sig_bars(px+POP_PAD, ry+(WR_H-15)/2, g_wnets[i].signal);
        /* SSID */
        int nx=px+POP_PAD+26;
        uint32_t nc=sel?POP_ROW_SEL_L:POP_TXT;
        uint32_t nb=sel?POP_ROW_SEL:POP_BG;
        ts(nx, ry+(WR_H-tgh())/2, g_wnets[i].ssid, nc, nb);
        /* Connected badge */
        if(g_wconn_ok&&sel&&wifi_status()==WIFI_CONNECTED)
            pbadge(px+POP_W-76, ry+(WR_H-tgh()-6)/2, "connected", COL_OK_BG, COL_OK_DK);
        /* Lock / open badge */
        if(g_wnets[i].secured)
            draw_lock(px+POP_W-20, ry+(WR_H-13)/2, POP_TXT_HINT);
        else
            pbadge(px+POP_W-50, ry+(WR_H-tgh()-6)/2, "open", POP_BG2, POP_TXT_HINT);
        /* Row divider */
        if(i<g_wcnt-1)
            gfx_fill_rect(px+POP_PAD,ry+WR_H-1,POP_W-POP_PAD*2,1,POP_SEP);
        ry+=WR_H;
    }

    /* Password field */
    if(g_wsel>=0&&g_wnets[g_wsel].secured){
        ry+=8;
        /* Password area card — matches HTML .pw-area */
        int pw_h=tgh()+4+WPW_H+20;
        gfx_fill_rect_rounded(px+POP_PAD,ry,POP_W-POP_PAD*2,pw_h,8,POP_BG2);
        gfx_draw_rect_rounded(px+POP_PAD,ry,POP_W-POP_PAD*2,pw_h,8,POP_BDR);
        char lbl[80]; tb_scopy(lbl,"Password — ",11);
        int ll=tb_slen(lbl); tb_scopy(lbl+ll,g_wnets[g_wsel].ssid,64);
        font_atlas_draw_str(px+POP_PAD+10, ry+8, lbl,
                            POP_TXT_DIM, POP_BG2, TB_FONT_SM);
        ry+=tgh()+14;
        pinput(px+POP_PAD+10,ry,POP_W-POP_PAD*2-20,WPW_H,
               g_wpw,"Wi-Fi password",g_wpw_foc,1);
        ry+=WPW_H+10;
    } else ry+=10;

    /* Status text */
    if(g_wconn_fail)
        ts(px+POP_PAD,ry-4,"Connection failed.",COL_ERR,POP_BG);
    else if(g_wconn_ok)
        ts(px+POP_PAD,ry-4,"Connected!",COL_OK,POP_BG);

draw_buttons:;
    /* Full-width gradient Connect button */
    int bx=px+POP_PAD, bw=POP_W-POP_PAD*2;
    int br=g_prect.y+wpop_h()-WBT_H-10;
    pgradbtn(bx, br, bw, WBT_H, g_wconn_ok?"Continue":"Connect");
}

/* Full-width gradient action button — matches HTML .pop-action */
static void pgradbtn(int x,int y,int w,int h,const char *txt){
    for(int i=0;i<w;i++){
        int r2=(int)((0x0E*(w-i)+0x63*i)/w);
        int g2=(int)((0xA5*(w-i)+0x66*i)/w);
        int b2=(int)((0xE9*(w-i)+0xF1*i)/w);
        gfx_fill_rect(x+i,y,1,h,(uint32_t)(r2<<16|g2<<8|b2));
    }
    gfx_fill_rect_rounded(x,y,w,h,8,0);
    for(int i=0;i<w;i++){
        int r2=(int)((0x0E*(w-i)+0x63*i)/w);
        int g2=(int)((0xA5*(w-i)+0x66*i)/w);
        int b2=(int)((0xE9*(w-i)+0xF1*i)/w);
        gfx_fill_rect(x+i,y,1,h,(uint32_t)(r2<<16|g2<<8|b2));
    }
    int th=font_atlas_glyph_h(TB_FONT_MD);
    int tw=font_atlas_str_w(txt,TB_FONT_MD);
    font_atlas_draw_str(x+(w-tw)/2, y+(h-th)/2, txt, 0xFFFFFF, 0xFF000000u, TB_FONT_MD);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * POPUP: Bluetooth
 * ═══════════════════════════════════════════════════════════════════════════ */
#define BR_H  52
#define BP_W  72
#define BP_H  28

static void draw_popup_bt(void){
    int ph=POP_HDR_H+8+g_bcnt*BR_H+12; if(ph<POP_HDR_H+90)ph=POP_HDR_H+90;
    popup_open_rect(TRAY_BT, POP_W, ph);
    popup_shell("Bluetooth");
    popup_header_icon(icon_bt);
    int px=g_prect.x, ry=g_prect.y+POP_HDR_H+8;

    if(g_bcnt==0){
        font_atlas_draw_str(px+POP_PAD, ry+14,
                            "No devices found.", POP_TXT_HINT, POP_BG, TB_FONT_MD);
        return;
    }

    for(int i=0;i<g_bcnt;i++){
        int paired=g_bdevs[i].paired;
        /* BT icon — indigo when paired, dim when not */
        icon_at(px+POP_PAD+10, ry+BR_H/2,
                icon_bt, paired?COL_BLUE:POP_TXT_HINT);
        /* Name + type stacked */
        int ty2=ry+(BR_H-tgh()*2-4)/2;
        ts(px+POP_PAD+30, ty2,               g_bdevs[i].name, POP_TXT,     POP_BG);
        font_atlas_draw_str(px+POP_PAD+30, ty2+tgh()+3,
                            g_bdevs[i].type, POP_TXT_HINT, POP_BG, TB_FONT_SM);
        /* Pair / Paired button */
        int bx2=px+POP_W-BP_W-POP_PAD, by=ry+(BR_H-BP_H)/2;
        if(paired){
            /* Green "Paired" badge — HTML .bt-pbtn.p */
            gfx_fill_rect_rounded(bx2,by,BP_W,BP_H,7,COL_OK_BG);
            gfx_draw_rect_rounded(bx2,by,BP_W,BP_H,7,COL_OK);
            tsc(bx2+BP_W/2, by+(BP_H-tgh())/2, "Paired", COL_OK_DK, COL_OK_BG);
        } else {
            /* Secondary "Pair" button — HTML .bt-pbtn */
            gfx_fill_rect_rounded(bx2,by,BP_W,BP_H,7,POP_BTN_S_BG);
            gfx_draw_rect_rounded(bx2,by,BP_W,BP_H,7,POP_BTN_S_BDR);
            tsc(bx2+BP_W/2, by+(BP_H-tgh())/2, "Pair", POP_BTN_S_FG, POP_BTN_S_BG);
        }
        if(i<g_bcnt-1)
            gfx_fill_rect(px+POP_PAD,ry+BR_H-1,POP_W-POP_PAD*2,1,POP_SEP);
        ry+=BR_H;
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * POPUP: LAN
 * ═══════════════════════════════════════════════════════════════════════════ */
#define LC_H  56
#define LT_H  34
#define LF_H  32

static const char *lan_flbl[5]={"IP Address","Subnet Mask","Gateway","DNS 1","DNS 2"};
static const char *lan_fph [5]={"192.168.1.100","255.255.255.0","192.168.1.1","8.8.8.8","8.8.4.4"};

static int lan_ph(void){
    int h=POP_HDR_H+8+LC_H+10+LT_H+10;
    h+=(g_lmode==LAN_IP_STATIC)?(5*(LF_H+20)+8):36;
    h+=LT_H+14; return h;
}

static void draw_popup_lan(void){
    popup_open_rect(TRAY_LAN,POP_W,lan_ph());
    popup_shell("Wired LAN");
    popup_header_icon(icon_lan);
    int px=g_prect.x, ry=g_prect.y+POP_HDR_H+8;

    /* Adapter status card — HTML .lan-st */
    gfx_fill_rect_rounded(px+POP_PAD,ry,POP_W-POP_PAD*2,LC_H,8,POP_BG2);
    gfx_draw_rect_rounded(px+POP_PAD,ry,POP_W-POP_PAD*2,LC_H,8,POP_BDR);
    if(g_lhas){
        /* Status dot — HTML .lan-dot with box-shadow glow */
        uint32_t dc=g_ladapter.link_up?COL_OK:POP_TXT_HINT;
        ie(px+POP_PAD+16, ry+LC_H/2, 5, 5, dc);
        gfx_draw_ellipse(px+POP_PAD+16, ry+LC_H/2, 7, 7, dc);  /* glow ring */
        /* Interface name + MAC */
        ts(px+POP_PAD+28, ry+12, g_ladapter.iface, POP_TXT,     POP_BG2);
        font_atlas_draw_str(px+POP_PAD+28, ry+28,
                            g_ladapter.mac, POP_TXT_HINT, POP_BG2, TB_FONT_SM);
        if(g_ladapter.link_up){
            char spd[16]; tb_itoa(g_ladapter.speed_mbps,spd);
            char sl[20]; tb_scopy(sl,spd,16);
            int n=tb_slen(sl); sl[n]='M';sl[n+1]='b';sl[n+2]='p';sl[n+3]='s';sl[n+4]=0;
            /* Active badge */
            int bw2=tsw(sl)+16;
            gfx_fill_rect_rounded(px+POP_W-POP_PAD-bw2,ry+(LC_H-tgh()-8)/2,
                                  bw2,tgh()+8,10,COL_OK_BG);
            gfx_draw_rect_rounded(px+POP_W-POP_PAD-bw2,ry+(LC_H-tgh()-8)/2,
                                  bw2,tgh()+8,10,COL_OK);
            tsc(px+POP_W-POP_PAD-bw2/2, ry+(LC_H-tgh())/2, sl, COL_OK_DK, COL_OK_BG);
        }
    } else {
        ts(px+POP_PAD+12,ry+(LC_H-tgh())/2,"No adapter found.",POP_TXT_HINT,POP_BG2);
    }
    ry+=LC_H+10;

    /* DHCP / Static IP toggle — HTML .tgl-row */
    int hw=(POP_W-POP_PAD*2-8)/2;
    const char *modes[2]={"DHCP (auto)","Static IP"};
    for(int i=0;i<2;i++){
        int sel=((int)g_lmode==i);
        int bx2=px+POP_PAD+i*(hw+8);
        /* HTML .tgl and .tgl.a */
        uint32_t bg=sel?0xEFF8FE:POP_BG2;
        uint32_t bdr=sel?0x0EA5E9:POP_BDR;
        uint32_t fg2=sel?0x0EA5E9:POP_TXT_DIM;
        gfx_fill_rect_rounded(bx2,ry,hw,LT_H,7,bg);
        gfx_draw_rect_rounded(bx2,ry,hw,LT_H,7,bdr);
        if(sel) gfx_fill_rect(bx2,ry+(LT_H-18)/2,3,18,0x0EA5E9);
        tsc(bx2+hw/2,ry+(LT_H-tgh())/2,modes[i],fg2,bg);
    }
    ry+=LT_H+10;

    if(g_lmode==LAN_IP_DHCP){
        /* DHCP info card — HTML .info-card style */
        gfx_fill_rect_rounded(px+POP_PAD,ry,POP_W-POP_PAD*2,32,6,0xEFF8FE);
        gfx_draw_rect_rounded(px+POP_PAD,ry,POP_W-POP_PAD*2,32,6,0xBAE6FD);
        ts(px+POP_PAD+10,ry+(32-tgh())/2,"DHCP — IP assigned automatically.",
           0x0284C7, 0xEFF8FE);
        ry+=40;
    } else {
        for(int i=0;i<5;i++){
            int foc=(g_lffoc==i);
            font_atlas_draw_str(px+POP_PAD, ry, lan_flbl[i],
                                POP_TXT_DIM, POP_BG, TB_FONT_SM);
            ry+=tgh()+4;
            pinput(px+POP_PAD,ry,POP_W-POP_PAD*2,LF_H,g_lf[i],lan_fph[i],foc,0);
            ry+=LF_H+12;
        }
    }

    /* Apply / Continue button */
    if(g_lcfg){
        char ip_str[16]=""; lan_get_ip(ip_str,16);
        char msg[40]; tb_scopy(msg,"Applied: ",9);
        int ml=tb_slen(msg); tb_scopy(msg+ml,ip_str,16);
        ts(px+POP_PAD,ry,msg,COL_OK,POP_BG);
        ry+=tgh()+6;
    }
    pgradbtn(px+POP_PAD, ry+4, POP_W-POP_PAD*2, LT_H,
             g_lcfg?"Continue":"Apply");
}

/* ═══════════════════════════════════════════════════════════════════════════
 * POPUP: Sound
 * ═══════════════════════════════════════════════════════════════════════════ */
#define SR_H  42
#define SV_H  22

static void draw_vol_bar(int x,int y,int w,int vol,int muted){
    uint32_t fill=muted?VOL_MUTE_FG:VOL_FILL;
    int bh=6, by2=y+(SV_H-bh)/2;
    gfx_fill_rect_rounded(x,by2,w,bh,3,VOL_EMPTY);
    int fw=vol*w/100; if(fw>0) gfx_fill_rect_rounded(x,by2,fw,bh,3,fill);
    /* Slider thumb */
    int tx=x+fw; if(tx<x+4)tx=x+4; if(tx>x+w-4)tx=x+w-4;
    gfx_fill_ellipse(tx,y+SV_H/2,8,8,0xFFFFFF);
    gfx_draw_ellipse(tx,y+SV_H/2,8,8,fill);
    gfx_fill_ellipse(tx,y+SV_H/2,4,4,fill);
    /* Percentage label */
    char vb[8]; tb_itoa(vol,vb);
    font_atlas_draw_str(tx+12,y+(SV_H-font_atlas_glyph_h(TB_FONT_SM))/2,
                        vb, POP_TXT_DIM, POP_BG, TB_FONT_SM);
}

static int snd_ph(void){
    int h=POP_HDR_H+8;
    h+=font_atlas_glyph_h(TB_FONT_SM)+8;  /* "Output" label */
    h+=g_ocnt*SR_H+14;                    /* device rows + sep */
    h+=font_atlas_glyph_h(TB_FONT_SM)+8;  /* "Volume" label */
    h+=SV_H+14;                           /* vol slider + sep */
    h+=font_atlas_glyph_h(TB_FONT_SM)+8;  /* "Microphone" label */
    h+=SV_H+12;
    return h;
}

static void draw_popup_sound(void){
    popup_open_rect(TRAY_VOL,SND_POP_W,snd_ph());
    popup_shell("Sound & Microphone");
    popup_header_icon(icon_vol_high);
    int px=g_prect.x, pw=g_prect.w, ry=g_prect.y+POP_HDR_H+8;

    /* Output section */
    font_atlas_draw_str(px+POP_PAD, ry, "Output",
                        POP_TXT_HINT, POP_BG, TB_FONT_SM);
    ry+=font_atlas_glyph_h(TB_FONT_SM)+8;

    for(int i=0;i<g_ocnt;i++){
        int sel=(i==g_osel);
        /* Device row — matches HTML .snd-dev */
        uint32_t rbg=sel?0xFFFFFF:POP_BG2;
        uint32_t rbdr=sel?0x0EA5E9:0x00000000;
        gfx_fill_rect_rounded(px+POP_PAD,ry+2,pw-POP_PAD*2,SR_H-4,7,rbg);
        if(sel){
            gfx_draw_rect_rounded(px+POP_PAD,ry+2,pw-POP_PAD*2,SR_H-4,7,rbdr);
            /* Focus glow — 3px outer ring */
            gfx_draw_rect_rounded(px+POP_PAD-2,ry,pw-POP_PAD*2+4,SR_H,9,0xBAE6FD);
        }
        /* Volume icon */
        int lv=g_muted?0:g_vol>60?3:g_vol>20?2:1;
        const uint8_t *vm=(lv==0)?icon_vol_mute:(lv<=1)?icon_vol_low:icon_vol_high;
        icon_at(px+POP_PAD+18, ry+SR_H/2, vm, sel?0x0EA5E9:POP_TXT_HINT);
        /* Device name */
        ts(px+POP_PAD+34, ry+(SR_H-tgh())/2,
           g_outs[i].name, sel?0x0EA5E9:POP_TXT, rbg);
        /* "Active" badge when selected */
        if(sel){
            int bw2=tsw("Active")+14;
            gfx_fill_rect_rounded(px+pw-POP_PAD-bw2,ry+(SR_H-tgh()-6)/2,
                                  bw2,tgh()+6,10,0x0EA5E9);
            tsc(px+pw-POP_PAD-bw2/2,ry+(SR_H-tgh())/2,"Active",0xFFFFFF,0x0EA5E9);
        }
        ry+=SR_H;
    }

    psep(ry); ry+=12;

    /* Volume slider */
    font_atlas_draw_str(px+POP_PAD, ry, "Volume",
                        POP_TXT_HINT, POP_BG, TB_FONT_SM);
    ry+=font_atlas_glyph_h(TB_FONT_SM)+6;
    /* Mute toggle pill */
    int mb_w=tsw(g_muted?"Muted":"On")+20;
    uint32_t mbg=g_muted?0xFFF1F2:POP_BG2;
    uint32_t mbdr=g_muted?0xF43F5E:POP_BDR;
    uint32_t mfc=g_muted?0xF43F5E:POP_BTN_S_FG;
    gfx_fill_rect_rounded(px+POP_PAD,ry,mb_w,SV_H,SV_H/2,mbg);
    gfx_draw_rect_rounded(px+POP_PAD,ry,mb_w,SV_H,SV_H/2,mbdr);
    tsc(px+POP_PAD+mb_w/2,ry+(SV_H-tgh())/2,g_muted?"Muted":"On",mfc,mbg);
    int slx=px+POP_PAD+mb_w+10;
    int slw=pw-POP_PAD*2-mb_w-10-40;
    draw_vol_bar(slx,ry,slw,g_vol,g_muted);
    ry+=SV_H+14;

    psep(ry); ry+=10;

    /* Microphone slider */
    font_atlas_draw_str(px+POP_PAD, ry, "Microphone",
                        POP_TXT_HINT, POP_BG, TB_FONT_SM);
    ry+=font_atlas_glyph_h(TB_FONT_SM)+6;
    /* Mic icon inline */
    icon_at(px+POP_PAD+10, ry+SV_H/2, icon_mic, POP_TXT_HINT);
    draw_vol_bar(px+POP_PAD+24,ry,pw-POP_PAD*2-24-40,g_micvol,0);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * POPUP: Keyboard layout
 * ═══════════════════════════════════════════════════════════════════════════ */
static const struct{ const char *id, *name; } kl[4]={
    {"us","US QWERTY"},{"hu","HU QWERTZ"},{"de","DE QWERTZ"},{"fr","FR AZERTY"},
};

static void draw_popup_kbd(void){
    int rh=POP_ROW_H;
    int ph=POP_HDR_H+4*rh+8;
    popup_open_rect(TRAY_KBD,KBD_POP_W,ph);
    popup_shell("Keyboard");
    popup_header_icon(icon_kbd);
    int px=g_prect.x, ry=g_prect.y+POP_HDR_H+4;

    for(int i=0;i<4;i++){
        int sel=kbd_active_layout&&tb_streq(kbd_active_layout->id,kl[i].id);
        /* Row bg — HTML .kbd-row / .kbd-row.sel */
        uint32_t rbg=sel?0xEFF8FE:POP_BG;
        gfx_fill_rect(px+1,ry,KBD_POP_W-2,rh,rbg);
        if(sel) gfx_fill_rect(px+1,ry+(rh-20)/2,3,20,0x0EA5E9);

        /* Language code badge */
        char code[4]; code[0]=kl[i].id[0]&~0x20;
        code[1]=kl[i].id[1]?(kl[i].id[1]&~0x20):0; code[2]=0;
        int bw=tsw(code)+12, bh=tgh()+6;
        uint32_t bbg=sel?0x0EA5E9:POP_BG2;
        uint32_t bfg=sel?0xFFFFFF:POP_TXT_HINT;
        gfx_fill_rect_rounded(px+POP_PAD,ry+(rh-bh)/2,bw,bh,4,bbg);
        tsc(px+POP_PAD+bw/2, ry+(rh-tgh())/2, code, bfg, bbg);

        /* Layout name — HTML .kbd-name */
        ts(px+POP_PAD+bw+8, ry+(rh-tgh())/2, kl[i].name,
           sel?0x0EA5E9:POP_TXT, rbg);

        /* Checkmark on selected — HTML ✓ */
        if(sel){
            int tw=font_atlas_str_w("✓",TB_FONT_MD);
            font_atlas_draw_str(px+KBD_POP_W-POP_PAD-tw,
                                ry+(rh-tgh())/2,
                                "✓", 0x0EA5E9, rbg, TB_FONT_MD);
        }

        /* Row divider */
        if(i<3) gfx_fill_rect(px+POP_PAD,ry+rh-1,KBD_POP_W-POP_PAD*2,1,POP_SEP);
        ry+=rh;
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Popup dispatch
 * ═══════════════════════════════════════════════════════════════════════════ */
static void draw_active_popup(void){
    switch(g_popup){
    case POP_NOTIF: draw_popup_notif(); break;
    case POP_WIFI:  draw_popup_wifi();  break;
    case POP_BT:    draw_popup_bt();    break;
    case POP_LAN:   draw_popup_lan();   break;
    case POP_SOUND: draw_popup_sound(); break;
    case POP_KBD:   draw_popup_kbd();   break;
    default: break;
    }
}

static pop_id_t tray_to_pop(tray_id_t t){
    switch(t){
    case TRAY_NOTIF: return POP_NOTIF;
    case TRAY_MIC: case TRAY_VOL: return POP_SOUND;
    case TRAY_KBD:   return POP_KBD;
    case TRAY_LAN:   return POP_LAN;
    case TRAY_WIFI:  return POP_WIFI;
    case TRAY_BT:    return POP_BT;
    default:         return POP_NONE;
    }
}

static void fetch_wifi(void){
    g_wcnt=wifi_scan(g_wnets,WIFI_MAX); if(g_wcnt<0)g_wcnt=0;
    g_wsel=-1;g_wpw[0]=0;g_wpwlen=0;g_wconn_ok=0;g_wconn_fail=0;g_wpw_foc=0;
}
static void fetch_bt(void){ g_bcnt=bt_scan(g_bdevs,BT_MAX); if(g_bcnt<0)g_bcnt=0; }
static void fetch_lan(void){
    g_lhas=(lan_get_adapter(&g_ladapter)==0);
    g_lmode=LAN_IP_DHCP; g_lcfg=0;
    for(int i=0;i<5;i++){g_lf[i][0]=0;g_lflen[i]=0;}
}
static void fetch_sound(void){
    g_ocnt=sound_enum_outputs(g_outs,OUT_MAX); if(g_ocnt<0)g_ocnt=0;
    g_icnt=sound_enum_inputs(g_ins,IN_MAX);    if(g_icnt<0)g_icnt=0;
    for(int i=0;i<g_ocnt;i++) if(g_outs[i].is_default){g_osel=i;break;}
    g_vol=sound_get_volume(); g_muted=sound_get_mute(); g_micvol=sound_get_mic_volume();
}

static void internal_open(pop_id_t p){
    if(g_popup!=POP_NONE){
        /* Erase the currently-open popup before drawing the new one */
        int ex = g_prect.x - 4;
        int ey = g_prect.y - 4;
        int ew = g_prect.w + 8;
        int eh = g_prect.h + 12;
        if(g_repaint_cb){
            g_repaint_cb(ex, ey, ew, eh);
        } else {
            gfx_fill_rect(ex, ey, ew, eh, 0xF0F4F8);
        }
    }
    g_popup=p;
    if(p==POP_WIFI)  fetch_wifi();
    if(p==POP_BT)    fetch_bt();
    if(p==POP_LAN)   fetch_lan();
    if(p==POP_SOUND) fetch_sound();
    draw_active_popup();
}

static void internal_close(void){
    if(g_popup==POP_NONE) return;
    /* Restore the area the popup covered.
     * If the caller registered a repaint callback use it so the wizard/desktop
     * redraws the correct content.  Fall back to a neutral fill only when no
     * callback is available (should not happen in normal boot flow).          */
    int ex = g_prect.x - 4;
    int ey = g_prect.y - 4;
    int ew = g_prect.w + 8;
    int eh = g_prect.h + 12;
    g_popup = POP_NONE;
    if(g_repaint_cb){
        g_repaint_cb(ex, ey, ew, eh);
    } else {
        /* Fallback: fill with desktop background colour instead of black */
        gfx_fill_rect(ex, ey, ew, eh, 0xF0F4F8);
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Click handling inside a popup
 * ═══════════════════════════════════════════════════════════════════════════ */
static void handle_popup_click(int mx,int my){
    int px=g_prect.x,py=g_prect.y,pw=g_prect.w;

    /* Close button */
    int cbx=px+pw-POP_CLOSE-8, cby=py+(POP_HDR_H-POP_CLOSE)/2;
    if(mx>=cbx&&mx<cbx+POP_CLOSE&&my>=cby&&my<cby+POP_CLOSE){
        internal_close(); taskbar_draw(); return;
    }

    switch(g_popup){

    case POP_WIFI: {
        int ry=py+POP_HDR_H+8;
        for(int i=0;i<g_wcnt;i++){
            if(mx>=px&&mx<px+pw&&my>=ry&&my<ry+WR_H){
                if(g_wsel!=i){
                    g_wsel=i;g_wpw[0]=0;g_wpwlen=0;
                    g_wconn_ok=0;g_wconn_fail=0;
                    g_wpw_foc=g_wnets[i].secured;
                }
                draw_active_popup(); return;
            }
            ry+=WR_H;
        }
        if(g_wsel>=0&&g_wnets[g_wsel].secured){
            ry+=tgh()+4+4;
            if(mx>=px+POP_PAD&&mx<px+pw-POP_PAD&&my>=ry&&my<ry+WPW_H){
                g_wpw_foc=1; draw_active_popup(); return;
            }
            ry+=WPW_H+10;
        } else ry+=10;
        int skip_w=tsw("Skip")+20, conn_w=tsw("Connect")+24;
        int bx=px+pw-POP_PAD-conn_w;
        int br=py+wpop_h()-WBT_H-10;
        if(mx>=bx&&mx<bx+conn_w&&my>=br&&my<br+WBT_H){
            if(g_wconn_ok){internal_close();taskbar_draw();return;}
            if(g_wsel<0) return;
            int r=wifi_connect(g_wnets[g_wsel].ssid,g_wnets[g_wsel].secured?g_wpw:"");
            if(r==0){g_wconn_ok=1;g_icons[TRAY_WIFI].connected=1;}
            else     g_wconn_fail=1;
            draw_active_popup(); draw_tray_icon(TRAY_WIFI); return;
        }
        if(mx>=bx-skip_w-8&&mx<bx-8&&my>=br&&my<br+WBT_H){
            internal_close(); taskbar_draw();
        }
        break;
    }

    case POP_BT: {
        int ry=py+POP_HDR_H+8;
        for(int i=0;i<g_bcnt;i++){
            int bx2=px+pw-BP_W-POP_PAD, by=ry+(BR_H-BP_H)/2;
            if(mx>=bx2&&mx<bx2+BP_W&&my>=by&&my<by+BP_H){
                if(!g_bdevs[i].paired){
                    int r=bt_pair(g_bdevs[i].addr);
                    if(r==0){g_bdevs[i].paired=1;g_icons[TRAY_BT].connected=1;}
                    draw_active_popup(); draw_tray_icon(TRAY_BT);
                }
                return;
            }
            ry+=BR_H;
        }
        break;
    }

    case POP_LAN: {
        int ry=py+POP_HDR_H+8+LC_H+8;
        int hw=(pw-POP_PAD*2-8)/2;
        for(int i=0;i<2;i++){
            int bx2=px+POP_PAD+i*(hw+8);
            if(mx>=bx2&&mx<bx2+hw&&my>=ry&&my<ry+LT_H){
                g_lmode=(lan_ip_mode_t)i; g_lcfg=0;
                draw_active_popup(); return;
            }
        }
        ry+=LT_H+8;
        if(g_lmode==LAN_IP_STATIC){
            for(int i=0;i<5;i++){
                int ffy=ry+tgh()+2;
                if(mx>=px+POP_PAD&&mx<px+pw-POP_PAD&&my>=ffy&&my<ffy+LF_H){
                    g_lffoc=i; draw_active_popup(); return;
                }
                ry+=tgh()+2+LF_H+10;
            }
        } else ry+=36;
        int bw=tsw(g_lcfg?"Continue":"Apply")+24;
        if(mx>=px+pw-POP_PAD-bw&&mx<px+pw-POP_PAD&&my>=ry+4&&my<ry+4+LT_H){
            if(g_lcfg){internal_close();taskbar_draw();return;}
            lan_static_cfg_t sc;
            for(int i=0;i<5;i++) tb_scopy(((char**)&sc)[i],g_lf[i],16);
            int r=(g_lmode==LAN_IP_DHCP)?lan_configure(LAN_IP_DHCP,0)
                                        :lan_configure(LAN_IP_STATIC,&sc);
            if(r==0){g_lcfg=1;g_icons[TRAY_LAN].connected=1;}
            draw_active_popup(); draw_tray_icon(TRAY_LAN);
        }
        break;
    }

    case POP_SOUND: {
        int ry=py+POP_HDR_H+8+tgh()+6;
        for(int i=0;i<g_ocnt;i++){
            if(mx>=px&&mx<px+pw&&my>=ry&&my<ry+SR_H){
                if(i!=g_osel){g_osel=i;sound_set_output(g_outs[i].id);draw_active_popup();}
                return;
            }
            ry+=SR_H;
        }
        ry+=12+tgh()+4;
        int mb_w=tsw(g_muted?"Muted":"On")+18;
        /* Mute toggle */
        if(mx>=px+POP_PAD&&mx<px+POP_PAD+mb_w&&my>=ry&&my<ry+SV_H){
            g_muted=!g_muted;sound_set_mute(g_muted);
            draw_active_popup();draw_tray_icon(TRAY_VOL);return;
        }
        /* Volume slider */
        int slx=px+POP_PAD+mb_w+8, slw=g_prect.w-POP_PAD*2-mb_w-8-36;
        if(mx>=slx&&mx<slx+slw&&my>=ry-4&&my<ry+SV_H+4){
            g_vol=(mx-slx)*100/slw; if(g_vol<0)g_vol=0;if(g_vol>100)g_vol=100;
            sound_set_volume(g_vol);g_vdrag=1;
            draw_active_popup();draw_tray_icon(TRAY_VOL);
        }
        break;
    }

    case POP_KBD: {
        int ry=py+POP_HDR_H+4;
        for(int i=0;i<4;i++){
            int rh=POP_ROW_H-4;
            if(mx>=px&&mx<px+KBD_POP_W&&my>=ry&&my<ry+rh){
                kbd_set_layout(kl[i].id);
                draw_active_popup();draw_tray_icon(TRAY_KBD);return;
            }
            ry+=rh+1;
        }
        break;
    }

    default: break;
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Mouse callbacks (registered in taskbar_init)
 * ═══════════════════════════════════════════════════════════════════════════ */
static void on_click(int mx,int my,uint8_t btns){
    if(!(btns&1)) return;

    /* Click inside open popup */
    if(g_popup!=POP_NONE&&
       mx>=g_prect.x&&mx<g_prect.x+g_prect.w&&
       my>=g_prect.y&&my<g_prect.y+g_prect.h){
        handle_popup_click(mx,my); return;
    }

    /* Click on same icon that owns the open popup → close */
    if(g_popup!=POP_NONE){
        for(int i=0;i<TRAY_CLOCK;i++){
            if(tray_to_pop((tray_id_t)i)==g_popup&&rect_hit(&g_icons[i].rect,mx,my)){
                internal_close(); taskbar_draw(); return;
            }
        }
        internal_close(); taskbar_draw(); return;
    }

    /* Click on a tray icon → open its popup */
    for(int i=0;i<(int)TRAY_CLOCK;i++){
        if(rect_hit(&g_icons[i].rect,mx,my)){
            pop_id_t p=tray_to_pop((tray_id_t)i);
            if(p!=POP_NONE){ internal_open(p); draw_tray_icon(i); }
            return;
        }
    }
}

static void on_move(int mx,int my,uint8_t btns){
    /* Volume drag */
    if(g_popup==POP_SOUND&&g_vdrag&&(btns&1)){
        int mb_w=tsw(g_muted?"Muted":"On")+18;
        int slx=g_prect.x+POP_PAD+mb_w+8;
        int slw=g_prect.w-POP_PAD*2-mb_w-8-36;
        int nv=(mx-slx)*100/slw; if(nv<0)nv=0;if(nv>100)nv=100;
        if(nv!=g_vol){g_vol=nv;sound_set_volume(g_vol);draw_active_popup();draw_tray_icon(TRAY_VOL);}
        return;
    }
    if(!(btns&1)) g_vdrag=0;

    /* Hover state for each icon */
    for(int i=0;i<(int)TRAY_CLOCK;i++){
        int h=rect_hit(&g_icons[i].rect,mx,my);
        if(h!=g_icons[i].hovered){g_icons[i].hovered=h;draw_tray_icon(i);}
    }
    (void)my;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Public API
 * ═══════════════════════════════════════════════════════════════════════════ */

int taskbar_init(void){
    g_sw = (int)fb_get_width();
    g_sh = (int)fb_get_height();

    /* Init all font sizes used by the taskbar */
    font_atlas_init(TB_FONT_DATE);  /* 11px — clock date         */
    font_atlas_init(TB_FONT_SM);    /* 12px — brand, kbd badge   */
    font_atlas_init(TB_FONT_MD);    /* 13px — popup body default */
    font_atlas_init(TB_FONT_LG);    /* 14px — popup titles/rows  */
    font_atlas_init(TB_FONT_CK);    /* 16px — clock HH:MM        */

    wifi_init(); bt_init(); lan_init(); sound_init();

    g_icons[TRAY_LAN].connected  = (lan_status()  == LAN_CONNECTED);
    g_icons[TRAY_WIFI].connected = (wifi_status() == WIFI_CONNECTED);
    g_icons[TRAY_BT].connected   = 0;
    g_icons[TRAY_VOL].connected  = 1;
    g_icons[TRAY_MIC].connected  = 1;

    g_vol    = sound_get_volume();
    g_muted  = sound_get_mute();
    g_micvol = sound_get_mic_volume();

    layout_icons();
    mouse_set_click_cb(on_click);
    mouse_set_move_cb(on_move);

    serial_puts("[Taskbar] Initialized (v3, font_atlas anti-aliased TTF)\n");
    return 0;
}

/*
 * taskbar_apply_user_config
 * ─────────────────────────
 * Called by boot_flow.c immediately after setup_wizard_run() returns.
 * Seeds the clock from the wizard's chosen date/time and refreshes the
 * keyboard layout badge to match the chosen layout.
 */
void taskbar_apply_user_config(const wz_config_t *cfg){
    if(!cfg) return;

    /* Seed clock */
    g_ch  = cfg->hour;
    g_cm  = cfg->minute;
    g_cd  = cfg->day;
    g_cmo = cfg->month;
    g_cy  = cfg->year;

    /* The keyboard layout was already activated by setup_wizard_run() via
       kbd_set_layout(), so the badge just needs a redraw.                */
    draw_clock();
    draw_tray_icon(TRAY_KBD);

    serial_puts("[Taskbar] Config applied from wizard.\n");
}

/*
 * taskbar_set_time
 * ────────────────
 * Lightweight update called from the RTC / PIT tick handler.
 * Only repaints the clock region — does not touch icons or popups.
 */
void taskbar_set_time(int hour, int minute, int day, int month, int year){
    g_ch=hour; g_cm=minute; g_cd=day; g_cmo=month; g_cy=year;
    draw_clock();
}

void taskbar_draw(void){
    draw_taskbar_base();
    draw_clock();
    for(int i=0;i<(int)TRAY_CLOCK;i++) draw_tray_icon(i);
    if(g_popup!=POP_NONE) draw_active_popup();
}

void taskbar_tick(void){
    /* Poll hardware state — only redraw changed icons */
    int lc=(lan_status()==LAN_CONNECTED);
    int wc=(wifi_status()==WIFI_CONNECTED);
    if(lc != g_icons[TRAY_LAN].connected){
        g_icons[TRAY_LAN].connected=lc; draw_tray_icon(TRAY_LAN);
    }
    if(wc != g_icons[TRAY_WIFI].connected){
        g_icons[TRAY_WIFI].connected=wc; draw_tray_icon(TRAY_WIFI);
    }
    /* Clock is updated externally via taskbar_set_time() or here as fallback */
    draw_clock();
}

void taskbar_handle_mouse(int x,int y,uint8_t buttons){ on_click(x,y,buttons); }

void taskbar_handle_key(int c){
    if(g_popup==POP_NONE) return;

    /* Wi-Fi password input */
    if(g_popup==POP_WIFI&&g_wpw_foc){
        if(c=='\r'||c=='\n'){
            if(g_wsel>=0){
                int r=wifi_connect(g_wnets[g_wsel].ssid,g_wnets[g_wsel].secured?g_wpw:"");
                if(r==0){g_wconn_ok=1;g_icons[TRAY_WIFI].connected=1;}
                else     g_wconn_fail=1;
                draw_active_popup(); draw_tray_icon(TRAY_WIFI);
            }
        } else {
            pop_input_feed(g_wpw,&g_wpwlen,64,c);
            draw_active_popup();
        }
        return;
    }

    /* LAN static IP fields */
    if(g_popup==POP_LAN&&g_lmode==LAN_IP_STATIC){
        if(c=='\t'){g_lffoc=(g_lffoc+1)%5; draw_active_popup();}
        else{pop_input_feed(g_lf[g_lffoc],&g_lflen[g_lffoc],16,c); draw_active_popup();}
        return;
    }

    /* Sound volume keys */
    if(g_popup==POP_SOUND){
        if(c=='+'||c=='k'){if(g_vol<100){g_vol+=5;sound_set_volume(g_vol);draw_active_popup();draw_tray_icon(TRAY_VOL);}}
        if(c=='-'||c=='j'){if(g_vol>0)  {g_vol-=5;sound_set_volume(g_vol);draw_active_popup();draw_tray_icon(TRAY_VOL);}}
        if(c=='m'||c=='M'){g_muted=!g_muted;sound_set_mute(g_muted);draw_active_popup();draw_tray_icon(TRAY_VOL);}
        return;
    }

    /* Escape always closes */
    if(c==0x1B){internal_close(); taskbar_draw();}
}

void taskbar_open_popup (tray_id_t id){ internal_open(tray_to_pop(id)); }
void taskbar_close_popup(void)        { internal_close(); }
int  taskbar_popup_open (void)        { return g_popup!=POP_NONE; }
void taskbar_refresh_icon(tray_id_t id){ draw_tray_icon((int)id); }

/*
 * taskbar_set_repaint_cb
 * ──────────────────────
 * Register a callback that the taskbar invokes to restore the screen area
 * previously covered by a popup.  The wizard calls this once after
 * taskbar_init() so that popup close/switch repaints the wizard page
 * rather than leaving a black rectangle.
 *
 * Pass NULL to clear the callback (use fallback fill instead).
 */
void taskbar_set_repaint_cb(void (*cb)(int x, int y, int w, int h)){
    g_repaint_cb = (tb_repaint_fn)cb;
}