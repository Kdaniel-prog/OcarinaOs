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
#include "../i18n/locale.h"
#include "surface.h"
#include "display/font_atlas.h"
#include "display/fb.h"
#include "display/gfx.h"
#include "platform/serial.h"
#include "input/kbd.h"
#include "input/kbd_layout.h"
#include "input/mouse.h"
#include "net/wifi.h"
#include "net/bluetooth.h"
#include "net/lan.h"
#include "audio/sound.h"
#include "storage/ata.h"
#include "assets/icons/tray_icons.h"   /* pre-rasterized Material Design icon masks */
#include <stdint.h>
#include <stddef.h>

extern volatile uint64_t tick_count;   /* 100 Hz PIT counter from main.c */

/* ═══════════════════════════════════════════════════════════════════════════
 * Colour palette — modern frosted-glass dark design  (v3)
 * ═══════════════════════════════════════════════════════════════════════════ */

/* ── Taskbar strip ───────────────────────────────────────────────────────── */
#define TB_BG           0x0A0F1A
#define TB_TOP_LINE     0x1E2D45
#define TB_BRAND        0x7A9AB8
#define TB_SEP          0x1E2D45

/* ── Tray icon states ────────────────────────────────────────────────────── */
#define IC_FG           0x7090B0
#define IC_FG_HOV       0xC0D4E8
#define IC_FG_ACT       0x38BDF8
#define IC_BG_HOV       0x1A2840
#define IC_BG_OPEN      0x0C2236
#define IC_FG_NA        0x3A4A5E   /* hardware not available — dim gray         */
#define IC_DOT_ON       0x34D399
#define IC_DOT_OFF      0x243548
#define IC_DOT_RING     0x0A0F1A

/* ── Clock ──────────────────────────────────────────────────────────────── */
#define CK_TIME         0xE2EAF2
#define CK_DATE         0x94A8BC

/* ── Popup panel ─────────────────────────────────────────────────────────── */
#define POP_BG          0xF8FAFC
#define POP_BG2         0xF1F5F9
#define POP_BDR         0xE2E8F0
#define POP_HDR_TXT     0x0F172A
#define POP_SEP         0xE2E8F0
#define POP_TXT         0x0F172A
#define POP_TXT_DIM     0x475569
#define POP_TXT_HINT    0x94A3B8

/* ── Popup rows ─────────────────────────────────────────────────────────── */
#define POP_ROW_HOV     0xF8FAFC
#define POP_ROW_SEL     0xEFF8FF
#define POP_ROW_SEL_L   0x0EA5E9

/* ── Popup buttons ───────────────────────────────────────────────────────── */
#define POP_BTN_P       0x0EA5E9
#define POP_BTN_P_H     0x0284C7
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
#define COL_OK          0x10B981
#define COL_OK_BG       0xD1FAE5
#define COL_OK_DK       0x065F46
#define COL_ERR         0xF43F5E
#define COL_BLUE        0x6366F1
#define COL_BLUE_BG     0xEEF2FF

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
#define IC_W        40
#define IC_H        40
#define IC_R         8
#define DOT_R        3
#define SEP_H       22
#define CLOCK_W     96

#define POP_R       14
#define POP_W      320
#define POP_HDR_H   46
#define POP_PAD     12
#define POP_GAP      8
#define POP_CLOSE   22
#define POP_ROW_H   42
#define KBD_POP_W  220
#define SND_POP_W  320

static int g_sw, g_sh;
#define TB_Y          (g_sh - TASKBAR_H)
#define TB_SURF_EXTRA  660          /* pixels above taskbar reserved for popups */
#define POP_BTM_GAP      8          /* gap between popup bottom and taskbar top  */

/* Off-screen surface — taskbar + popup area */
static surface_t *g_tb_surface = NULL;

/* Render target helpers — push/pop so nesting with wizard target works */
static inline void tb_push(void) {
    if (g_tb_surface)
        gfx_push_target(g_tb_surface->pixels,
                        g_tb_surface->x, g_tb_surface->y,
                        g_tb_surface->w, g_tb_surface->h);
}
static inline void tb_pop(void) {
    if (g_tb_surface) { gfx_pop_target(); surface_mark_dirty(g_tb_surface); }
}

/* Zero a screen-space rect in the taskbar surface (makes it transparent so
 * the compositor shows whatever is below — wizard or background). */
static void tb_clear_rect(int x, int y, int w, int h){
    if(!g_tb_surface) return;
    int ox = g_tb_surface->x, oy = g_tb_surface->y;
    int sw = g_tb_surface->w, sh = g_tb_surface->h;
    int x0 = x - ox, y0 = y - oy;
    int x1 = x0 + w, y1 = y0 + h;
    if(x0 < 0) x0 = 0;
    if(y0 < 0) y0 = 0;
    if(x1 > sw) x1 = sw;
    if(y1 > sh) y1 = sh;
    for(int r = y0; r < y1; r++)
        for(int c = x0; c < x1; c++)
            g_tb_surface->pixels[r * sw + c] = 0;
    surface_mark_dirty(g_tb_surface);
}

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

/* ── Font sizes ─────────────────────────────────────────────────────────── */
#define TB_FONT_SM    12
#define TB_FONT_MD    13
#define TB_FONT_LG    14
#define TB_FONT_CK    16
#define TB_FONT_DATE  11

/* ── font_atlas wrappers ────────────────────────────────────────────────── */
static void ts(int x,int y,const char *s,uint32_t fg,uint32_t bg){
    font_atlas_draw_str(x,y,s,fg,bg,TB_FONT_MD);
}
static void ts_t(int x,int y,const char *s,uint32_t fg)
    __attribute__((unused));
static void ts_t(int x,int y,const char *s,uint32_t fg){
    font_atlas_draw_str(x,y,s,fg,0xFF000000u,TB_FONT_MD);
}
static void tsc(int cx,int y,const char *s,uint32_t fg,uint32_t bg){
    int x = cx - font_atlas_str_w(s,TB_FONT_MD)/2;
    font_atlas_draw_str(x,y,s,fg,bg,TB_FONT_MD);
}
static int tsw(const char *s){ return font_atlas_str_w(s,TB_FONT_MD); }
static int tgh(void){ return font_atlas_glyph_h(TB_FONT_MD); }

/* ═══════════════════════════════════════════════════════════════════════════
 * Tray icon atlas
 * ═══════════════════════════════════════════════════════════════════════════ */
static void tray_icon_draw(int x, int y,
                            const uint8_t *mask,
                            uint32_t fg, uint32_t bg)
{
    if(!mask) return;
    /* Write to the active render target (surface buffer or framebuffer).
     * Using gfx_rt_* respects the surface system: when called inside
     * tb_push/tb_pop the icon pixels land in the taskbar surface, not
     * directly on the framebuffer where the compositor would overwrite them. */
    uint32_t *buf    = gfx_rt_pixels();
    int        stride = gfx_rt_stride();
    int        ox     = gfx_rt_ox();
    int        oy     = gfx_rt_oy();
    int        bw     = gfx_rt_w();
    int        bh     = gfx_rt_h();
    int        transp = (bg == 0xFF000000u);

    int fg_r=(int)((fg>>16)&0xFF), fg_g=(int)((fg>>8)&0xFF), fg_b=(int)(fg&0xFF);
    int bg_r=(int)((bg>>16)&0xFF), bg_g=(int)((bg>>8)&0xFF), bg_b=(int)(bg&0xFF);

    for(int row=0; row<TRAY_ICON_SIZE; row++){
        int py = y + row;
        int ly = py - oy;
        if(ly < 0 || ly >= bh) continue;
        for(int col=0; col<TRAY_ICON_SIZE; col++){
            int px = x + col;
            int lx = px - ox;
            if(lx < 0 || lx >= bw) continue;
            uint32_t a = mask[row*TRAY_ICON_SIZE + col];
            if(a == 0){
                if(!transp) buf[ly*stride+lx] = 0xFF000000u | bg;
                continue;
            }
            if(a >= 254){ buf[ly*stride+lx] = 0xFF000000u | fg; continue; }
            int dr,dg2,db2;
            if(transp){
                uint32_t dst = buf[ly*stride+lx];
                dr=(int)((dst>>16)&0xFF); dg2=(int)((dst>>8)&0xFF); db2=(int)(dst&0xFF);
            } else { dr=bg_r; dg2=bg_g; db2=bg_b; }
            buf[ly*stride+lx] = 0xFF000000u | (uint32_t)(
                ((fg_r*(int)a + dr *(255-(int)a))>>8)<<16 |
                ((fg_g*(int)a + dg2*(255-(int)a))>>8)<<8  |
                ((fg_b*(int)a + db2*(255-(int)a))>>8));
        }
    }
}

static void icon_at(int cx, int cy, const uint8_t *mask, uint32_t fg){
    tray_icon_draw(cx - TRAY_ICON_SIZE/2,
                   cy - TRAY_ICON_SIZE/2,
                   mask, fg, 0xFF000000u);
}

static void ie(int x,int y,int rx,int ry,uint32_t c){ gfx_fill_ellipse(x,y,rx,ry,c); }
static void ip(int x,int y,int w, int h, uint32_t c){ gfx_fill_rect(x,y,w,h,c); }

static void draw_lock(int x,int y,uint32_t c){
    gfx_fill_rect(x+2,y,  6,1,c); gfx_fill_rect(x+1,y+1,8,1,c);
    gfx_fill_rect(x,  y+2,2,4,c); gfx_fill_rect(x+8,y+2,2,4,c);
    gfx_fill_rect(x,  y+6,10,7,c);
    gfx_fill_ellipse(x+5,y+9,2,2,0x0E1825); gfx_fill_rect(x+4,y+10,3,3,0x0E1825);
}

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
    POP_NOTIF, POP_VOL, POP_MIC, POP_KBD, POP_LAN, POP_WIFI, POP_BT, POP_CLOCK,
} pop_id_t;

static pop_id_t g_popup = POP_NONE;
static rect_t   g_prect;

/* Wi-Fi */
#define WIFI_MAX 8
static wifi_net_t g_wnets[WIFI_MAX];
static int g_wcnt=0, g_wsel=-1;
static char g_wpw[64]; static int g_wpwlen=0;
static int g_wpw_foc=0, g_wconn_ok=0, g_wconn_fail=0;
static int g_wscanned=0;   /* 1 after user presses Scan at least once */
static int g_wscan_ticks=0; /* >0 = Wi-Fi scan in progress (counts down) */
#define WSCAN_TICKS 90      /* ~0.9 s fake radio scan time               */

/* Bluetooth */
#define BT_MAX 8
static bt_dev_t g_bdevs[BT_MAX]; static int g_bcnt=0;
static int g_btscanned=0;  /* 1 after user presses Scan at least once */
static int g_btscan_ticks=0; /* >0 = BT scan in progress (counts down) */
#define BTSCAN_TICKS 120     /* ~1.2 s fake radio inquiry time           */

/* LAN */
static lan_adapter_t g_ladapter; static int g_lhas=0;
static lan_ip_mode_t g_lmode=LAN_IP_DHCP;
static int g_lcfg=0, g_lffoc=0;
static char g_lf[5][16]; static int g_lflen[5];

/* Sound */
#define OUT_MAX 4
#define IN_MAX  4
static sound_dev_t g_outs[OUT_MAX], g_ins[IN_MAX];
static int g_ocnt=0, g_icnt=0, g_osel=0, g_isel=0;
static int g_vol=75, g_muted=0, g_micvol=60;
static int g_vdrag=0, g_mdrag=0;

/* Clock */
static int g_ch=12, g_cm=0, g_cd=14, g_cmo=3, g_cy=2026;
/* Tick snapshot taken when taskbar_set_time() was last called.
 * Used to auto-advance g_ch/g_cm based on elapsed PIT ticks. */
static uint64_t g_time_tick_base = 0;   /* tick_count at last set_time */
static int      g_time_min_base  = 0;   /* total minutes at that point */

/* Calendar (viewed month/year — independent of displayed clock) */
static int g_cal_m=3, g_cal_y=2026;
static int g_cal_hover_day = 0; /* 0=none, 1-31 = hovered day */
static int g_cal_sel_day   = 0; /* 0=none, user-selected day  */
static int g_cal_nav_hov   = 0; /* 0=none, 1=prev, 2=next button hovered */

/* Per-popup row/button hover state (-1 = none, ≥0 = row index, 1 = button) */
static int g_whov     = -1; /* Wi-Fi:  hovered network row       */
static int g_wbtn_hov =  0; /* Wi-Fi:  Connect button hovered    */
static int g_bhov     = -1; /* BT:     hovered device row        */
static int g_bscn_hov =  0; /* BT:     Scan button hovered       */
static int g_khov     = -1; /* KBD:    hovered layout row        */
/* Keyboard layout manager state */
static int g_kb_active[4]  = {0,-1,-1,-1}; /* indices into kl[]   */
static int g_kb_nactive    = 1;             /* active layout count  */
static int g_kb_default    = 0;             /* active[] idx of dflt */
static int g_kb_add_mode   = 0;             /* 0=normal 1=add-lang  */
static int g_kb_add_hov    = -1;            /* hover in add submenu */
static int g_shov     = -1; /* Sound:  hovered output row        */
static int g_shov_in  = -1; /* Sound:  hovered input row         */
static int g_smute_hov=  0; /* Sound:  Mute/On button hovered    */
static int g_lhov     = -1; /* LAN:    -1=none 0=DHCP 1=Static  */
static int g_lbtn_hov =  0; /* LAN:    Apply/Continue hovered    */
static int g_lref_hov =  0; /* LAN:    Refresh button hovered    */

/* Popup open animation: counts down from POP_ANIM_FRAMES to 0 */
#define POP_ANIM_FRAMES  6
static int g_anim_frame = 0;

/* ═══════════════════════════════════════════════════════════════════════════
 * Repaint callback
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

    rx -= IC_W; g_icons[TRAY_VOL].rect  = (rect_t){rx,iy,IC_W,IC_H}; rx -= 8;

    rx -= IC_W; g_icons[TRAY_BT].rect   = (rect_t){rx,iy,IC_W,IC_H};
    rx -= IC_W; g_icons[TRAY_WIFI].rect = (rect_t){rx,iy,IC_W,IC_H};
    rx -= IC_W; g_icons[TRAY_LAN].rect  = (rect_t){rx,iy,IC_W,IC_H};
    rx -= 8;

    rx -= IC_W; g_icons[TRAY_KBD].rect  = (rect_t){rx,iy,IC_W,IC_H};
    rx -= IC_W; g_icons[TRAY_MIC].rect  = (rect_t){rx,iy,IC_W,IC_H};
    rx -= 8;
    rx -= IC_W; g_icons[TRAY_NOTIF].rect= (rect_t){rx,iy,IC_W,IC_H};
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Draw a single tray icon cell
 * ═══════════════════════════════════════════════════════════════════════════ */
static int icon_is_open(int id){
    return g_popup!=POP_NONE&&
      ((id==TRAY_NOTIF &&g_popup==POP_NOTIF)||
       (id==TRAY_MIC   &&g_popup==POP_MIC) ||
       (id==TRAY_VOL   &&g_popup==POP_VOL) ||
       (id==TRAY_KBD   &&g_popup==POP_KBD) ||
       (id==TRAY_LAN   &&g_popup==POP_LAN) ||
       (id==TRAY_WIFI  &&g_popup==POP_WIFI)||
       (id==TRAY_BT    &&g_popup==POP_BT)  ||
       (id==TRAY_CLOCK &&g_popup==POP_CLOCK));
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
    case TRAY_MIC:   icon_at(cx,cy,icon_mic, g_icnt>0 ? fg : IC_FG_NA); break;
    case TRAY_KBD: {
        const char *lid = kbd_active_layout ? kbd_active_layout->id : "us";
        char buf[4];
        buf[0] = lid[0] & ~0x20;
        buf[1] = lid[1] ? (lid[1] & ~0x20) : 0;
        buf[2] = 0;
        int tw = font_atlas_str_w(buf, TB_FONT_SM);
        int th = font_atlas_glyph_h(TB_FONT_SM);
        font_atlas_draw_str(cx-tw/2, cy-th/2, buf, fg, 0xFF000000u, TB_FONT_SM);
        return;
    }
    case TRAY_LAN:  icon_at(cx,cy,icon_lan,fg); break;
    case TRAY_WIFI: {
        int connected = (wifi_status()==WIFI_CONNECTED);
        icon_at(cx,cy,icon_wifi, connected ? fg : IC_FG);
        break;
    }
    case TRAY_BT:   icon_at(cx,cy,icon_bt, fg); break;
    case TRAY_VOL: {
        if(g_ocnt>0){
            int lv = g_muted?0 : g_vol>60?3 : g_vol>20?2 : g_vol>0?1 : 0;
            const uint8_t *vmask = (lv==0) ? icon_vol_mute :
                                   (lv<=1) ? icon_vol_low  : icon_vol_high;
            icon_at(cx,cy,vmask,fg);
        } else {
            icon_at(cx,cy,icon_vol_mute,IC_FG_NA);
        }
        break;
    }
    default: break;
    }

    int ddx = r->x + r->w - 8;
    int ddy = r->y + r->h - 8;
    uint32_t dot = g_icons[id].connected ? IC_DOT_ON : IC_DOT_OFF;
    ie(ddx, ddy, DOT_R+2, DOT_R+2, IC_DOT_RING);
    ie(ddx, ddy, DOT_R,   DOT_R,   dot);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Taskbar base strip + clock
 * ═══════════════════════════════════════════════════════════════════════════ */
static void draw_taskbar_base(void){
    gfx_fill_rect(0, TB_Y, g_sw, TASKBAR_H, TB_BG);
    gfx_fill_rect(0, TB_Y,   g_sw, 1, 0x243348);
    gfx_fill_rect(0, TB_Y+1, g_sw, 1, TB_TOP_LINE);

    int bfh = font_atlas_glyph_h(TB_FONT_SM);
    int bly = TB_Y + (TASKBAR_H - bfh) / 2;
    gfx_fill_rect_rounded(12, bly - 1, 6, bfh + 2, 2, 0x0284C7);
    font_atlas_draw_str(22, bly, "OcarinaOs", TB_BRAND, TB_BG, TB_FONT_SM);

    int shy = TB_Y + (TASKBAR_H - SEP_H) / 2;
    gfx_fill_rect(g_icons[TRAY_NOTIF].rect.x - 7, shy, 1, SEP_H, TB_SEP);
    int smid = (g_icons[TRAY_KBD].rect.x + IC_W + g_icons[TRAY_LAN].rect.x) / 2;
    gfx_fill_rect(smid, shy, 1, SEP_H, TB_SEP);
    gfx_fill_rect(g_icons[TRAY_VOL].rect.x - 5, shy, 1, SEP_H, TB_SEP);
    gfx_fill_rect(g_sw - CLOCK_W - 5, shy, 1, SEP_H, TB_SEP);
}

static void draw_clock(void){
    int cx = g_sw - CLOCK_W/2;
    int open = icon_is_open(TRAY_CLOCK);
    uint32_t bg = open                        ? IC_BG_OPEN
                : g_icons[TRAY_CLOCK].hovered ? IC_BG_HOV : TB_BG;

    gfx_fill_rect_rounded(g_sw - CLOCK_W, TB_Y, CLOCK_W, TASKBAR_H, IC_R, bg);

    char tbuf[6];
    tb_itoa2(g_ch,tbuf); tbuf[2]=':'; tb_itoa2(g_cm,tbuf+3); tbuf[5]=0;
    {
        int tw = font_atlas_str_w(tbuf, TB_FONT_CK);
        int th = font_atlas_glyph_h(TB_FONT_CK);
        int tx = cx - tw/2;
        int ty = TB_Y + (TASKBAR_H/2 - th)/2;
        font_atlas_draw_str(tx, ty, tbuf, CK_TIME, bg, TB_FONT_CK);
    }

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
        int dy = TB_Y + TASKBAR_H/2 + (TASKBAR_H/2 - dh)/2;
        font_atlas_draw_str(dx, dy, dbuf, CK_DATE, bg, TB_FONT_DATE);
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Popup shell helpers
 * ═══════════════════════════════════════════════════════════════════════════ */
static void popup_open_rect(int icon_id, int pw, int ph){
    const rect_t *ir = &g_icons[icon_id].rect;
    int px = ir->x + ir->w - pw;
    if(px < 10) px = 10;
    if(px+pw > g_sw-10) px = g_sw-pw-10;
    /* Slide animation: popup slides up just enough to reveal itself from behind the
     * taskbar.  Travel = 5% of popup height + gap — small, snappy overlap effect. */
    int max_slide = ph / 20 + POP_BTM_GAP;   /* ~5% of ph */
    int slide = (g_anim_frame > 0)
                ? (int)((long long)max_slide * g_anim_frame / POP_ANIM_FRAMES) : 0;
    int py = TB_Y - ph - POP_BTM_GAP + slide;
    g_prect = (rect_t){px, py, pw, ph};
}

static void popup_shell(const char *title){
    int x=g_prect.x,y=g_prect.y,w=g_prect.w,h=g_prect.h;
    /* drop shadow layers — height reduced so bottom aligns with popup bottom */
    gfx_fill_rect_rounded(x+3,y+6,w,h-6,POP_R,0xC8D4E0);
    gfx_fill_rect_rounded(x+1,y+2,w,h-2,POP_R,0xDDE4EE);
    /* panel body — pure white with all 4 corners rounded */
    gfx_fill_rect_rounded(x,y,w,h,POP_R,0xFFFFFF);
    /* header — rounded top corners (same radius as popup outline so they align),
     * then fill the header's own bottom rounded corners to give a straight bottom edge. */
    gfx_fill_rect_rounded(x,y,w,POP_HDR_H,POP_R,POP_BG);
    gfx_fill_rect(x,y+POP_HDR_H-POP_R,w,POP_R,POP_BG);
    gfx_draw_rect_rounded(x,y,w,h,POP_R,POP_BDR);
    /* icon badge 28×28 — subtle blue tint */
    int ico_x=x+10, ico_y=y+(POP_HDR_H-28)/2;
    gfx_fill_rect_rounded(ico_x,ico_y,28,28,8,0xEDF5FF);
    gfx_draw_rect_rounded(ico_x,ico_y,28,28,8,0xD0E8F8);
    /* separator below header */
    gfx_fill_rect(x,y+POP_HDR_H,w,1,POP_SEP);
    /* title — starts after 28px badge + gap */
    {
        int th=font_atlas_glyph_h(TB_FONT_LG);
        font_atlas_draw_str(x+46, y+(POP_HDR_H-th)/2,
                            title, POP_HDR_TXT, POP_BG, TB_FONT_LG);
    }
    /* close button — circle with border, transparent X */
    int cbx=x+w-POP_CLOSE-8, cby=y+(POP_HDR_H-POP_CLOSE)/2;
    gfx_fill_rect_rounded(cbx,cby,POP_CLOSE,POP_CLOSE,POP_CLOSE/2,0xE8EDF4);
    gfx_draw_rect_rounded(cbx,cby,POP_CLOSE,POP_CLOSE,POP_CLOSE/2,0xCBD5E1);
    {
        int th=font_atlas_glyph_h(TB_FONT_SM);
        int tw=font_atlas_str_w("x",TB_FONT_SM);
        font_atlas_draw_str(cbx+(POP_CLOSE-tw)/2,cby+(POP_CLOSE-th)/2,
                            "x",0x475569,0xFF000000u,TB_FONT_SM);
    }
}

static void popup_header_icon(const uint8_t *mask){
    /* centre the 20px icon inside the 28×28 badge */
    int ico_x=g_prect.x+10, ico_y=g_prect.y+(POP_HDR_H-28)/2;
    icon_at(ico_x+14, ico_y+14, mask, 0x0EA5E9);
}

static void psep(int y){ gfx_fill_rect(g_prect.x,y,g_prect.w,1,POP_SEP); }

static void pbtn(int x,int y,int w,int h,const char *txt,int primary,int hov)
    __attribute__((unused));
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

/* Forward declaration — pgradbtn_hov defined after draw_popup_wifi */
static void pgradbtn_hov(int x, int y, int w, int h, const char *txt, int hov);

static void pbadge(int x, int y, const char *txt, uint32_t bg, uint32_t fg){
    int bw=tsw(txt)+10, bh=tgh()+6;
    gfx_fill_rect_rounded(x,y,bw,bh,4,bg);
    ts(x+5,y+3,txt,fg,bg);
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
    popup_shell(loc(S_TB_NOTIF));
    popup_header_icon(icon_bell);
    int cy=g_prect.y+POP_HDR_H+32;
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
    /* Give extra space for the arc+shimmer scan animation */
    if(g_wscan_ticks > 0) return POP_HDR_H + 100 + WBT_H + 16;
    int h=POP_HDR_H+8+g_wcnt*WR_H;
    if(g_wsel>=0&&g_wnets[g_wsel].secured) h+=WPW_H+14;
    h+=WBT_H+14; if(h<POP_HDR_H+88)h=POP_HDR_H+88;
    return h;
}

static void draw_popup_wifi(void){
    popup_open_rect(TRAY_WIFI, POP_W, wpop_h());
    popup_shell(loc(S_TB_WIFI));
    popup_header_icon(icon_wifi);
    int px=g_prect.x, ry=g_prect.y+POP_HDR_H+8;

    if(g_wscan_ticks > 0){
        int elapsed = WSCAN_TICKS - g_wscan_ticks;
        int cxc = px + POP_W/2;
        int arc_cy = ry + 42;   /* centre of the WiFi arc icon */

        /* ── Pulsing WiFi arcs (outer → inner, each carved as a ring) ── */
        /* radii[i] = {outer_r, inner_r}, phase_start (cycle period = 30) */
        int arc_phase = elapsed % 30;
        int ao[3] = {30, 19, 10};  /* outer radii          */
        int ai[3] = {22, 13,  6};  /* inner radii (carve)  */
        int ab[3] = {20, 10,  0};  /* phase start per ring */
        for(int a = 0; a < 3; a++){
            int lit = (arc_phase >= ab[a]) && (arc_phase < ab[a]+10);
            uint32_t col = lit ? 0x0EA5E9u : 0xBAE6FDu;
            /* fill top-half disk, then carve inner → creates arc ring */
            gfx_fill_ellipse_partial(cxc, arc_cy, ao[a], ao[a],
                                     arc_cy-ao[a], arc_cy, col);
            gfx_fill_ellipse_partial(cxc, arc_cy, ai[a], ai[a],
                                     arc_cy-ai[a], arc_cy, POP_BG);
        }
        /* dot always lit */
        gfx_fill_ellipse(cxc, arc_cy+5, 4, 4, 0x0EA5E9u);

        /* ── Centered "Scanning…" text ─────────────────────────────── */
        int dot_ct = (elapsed / 8) % 4;
        char stxt[16]; int si = 0;
        const char *sl = "Scanning";
        while(sl[si]){ stxt[si]=sl[si]; si++; }
        for(int d = 0; d < dot_ct; d++) stxt[si++] = '.';
        stxt[si] = 0;
        int stw = font_atlas_str_w(stxt, TB_FONT_MD);
        font_atlas_draw_str(px+(POP_W-stw)/2, arc_cy+16,
                            stxt, 0x0EA5E9u, POP_BG, TB_FONT_MD);

        /* ── Bouncing shimmer bar ───────────────────────────────────── */
        int tkx  = px + POP_PAD + 10;
        int tkw  = POP_W - POP_PAD*2 - 20;   /* 276 px */
        int tky  = arc_cy + 36;
        int pw2  = tkw / 3;                   /* ~92 px pulse width */
        int trvl = tkw - pw2;                 /* travel distance    */
        int half = 18;
        int per  = half * 2;
        int pos  = elapsed % per;
        int off  = (pos <= half) ? pos*trvl/half : (per-pos)*trvl/half;
        /* track */
        gfx_fill_rect_rounded(tkx, tky, tkw, 5, 2, 0xE0F2FEu);
        /* gradient shimmer: bright (sky-400) centre fading to track edges */
        for(int i = 0; i < pw2; i++){
            int hp = pw2/2;
            int dist = (i < hp) ? i : pw2-1-i;
            int alp  = hp > 0 ? dist*255/hp : 255;
            int r2 = (0x38*alp + 0xB0*(255-alp))>>8;
            int g2 = (0xBD*alp + 0xD9*(255-alp))>>8;
            int b2 = (0xF8*alp + 0xFE*(255-alp))>>8;
            gfx_fill_rect(tkx+off+i, tky, 1, 5,
                          (uint32_t)(r2<<16|g2<<8|b2));
        }
        goto draw_buttons;
    }

    if(g_wcnt==0){
        const char *empty_msg =
            !wifi_has_adapter() ? "No Wi-Fi adapter found."  :
            g_wscanned          ? "No networks found."       :
                                  "Press Scan to search.";
        { int mw=font_atlas_str_w(empty_msg,TB_FONT_MD);
          font_atlas_draw_str(px+(POP_W-mw)/2, ry+10, empty_msg, POP_TXT_HINT, POP_BG, TB_FONT_MD); }
        goto draw_buttons;
    }

    for(int i=0;i<g_wcnt;i++){
        int sel=(i==g_wsel);
        int hov=(i==g_whov&&!sel);
        if(sel){
            gfx_fill_rect_rounded(px+4,ry+2,POP_W-8,WR_H-4,8,POP_ROW_SEL);
        } else if(hov){
            gfx_fill_rect(px+1,ry,POP_W-2,WR_H,POP_ROW_HOV);
        } else {
            gfx_fill_rect(px+1,ry,POP_W-2,WR_H,POP_BG);
        }
        draw_sig_bars(px+POP_PAD, ry+(WR_H-15)/2, g_wnets[i].signal);
        int nx=px+POP_PAD+26;
        uint32_t nc=sel?POP_ROW_SEL_L:POP_TXT;
        uint32_t nb=sel?POP_ROW_SEL:POP_BG;
        ts(nx, ry+(WR_H-tgh())/2, g_wnets[i].ssid, nc, nb);
        if(g_wconn_ok&&sel&&wifi_status()==WIFI_CONNECTED)
            pbadge(px+POP_W-76, ry+(WR_H-tgh()-6)/2, "connected", COL_OK_BG, COL_OK_DK);
        if(g_wnets[i].secured)
            draw_lock(px+POP_W-20, ry+(WR_H-13)/2, POP_TXT_HINT);
        else
            pbadge(px+POP_W-50, ry+(WR_H-tgh()-6)/2, "open", POP_BG2, POP_TXT_HINT);
        if(i<g_wcnt-1)
            gfx_fill_rect(px+POP_PAD,ry+WR_H-1,POP_W-POP_PAD*2,1,POP_SEP);
        ry+=WR_H;
    }

    if(g_wsel>=0&&g_wnets[g_wsel].secured){
        ry+=8;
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

    if(g_wconn_fail)
        ts(px+POP_PAD,ry-4,"Connection failed.",COL_ERR,POP_BG);
    else if(g_wconn_ok)
        ts(px+POP_PAD,ry-4,"Connected!",COL_OK,POP_BG);

draw_buttons:;
    int bx=px+POP_PAD, bw=POP_W-POP_PAD*2;
    int br=g_prect.y+wpop_h()-WBT_H-10;
    /* Label depends on state */
    const char *wbtn =
        !wifi_has_adapter()      ? "No Adapter"        :
        g_wscan_ticks > 0        ? "Scanning..."       :
        g_wconn_ok               ? "Continue"          :
        (g_wscanned&&g_wsel>=0)  ? "Connect"           :
        g_wscanned               ? "Scan Again"        :
                                   "Scan for Networks";
    pgradbtn_hov(bx, br, bw, WBT_H, wbtn, g_wbtn_hov);
}

/* Full-width gradient action button.
 * hov=0 → normal (sky-500→indigo-500), hov=1 → brighter (sky-400→indigo-400). */
static void pgradbtn_hov(int x,int y,int w,int h,const char *txt,int hov){
    int r0=hov?0x38:0x0E, g0=hov?0xBD:0xA5, b0=hov?0xF8:0xE9; /* left  */
    int r1=hov?0x81:0x63, g1=hov?0x81:0x66, b1=hov?0xF4:0xF1; /* right */
    for(int i=0;i<w;i++){
        int r2=(r0*(w-i)+r1*i)/w;
        int g2=(g0*(w-i)+g1*i)/w;
        int b2=(b0*(w-i)+b1*i)/w;
        gfx_fill_rect(x+i,y,1,h,(uint32_t)(r2<<16|g2<<8|b2));
    }
    gfx_fill_rect_rounded(x,y,w,h,8,0);
    for(int i=0;i<w;i++){
        int r2=(r0*(w-i)+r1*i)/w;
        int g2=(g0*(w-i)+g1*i)/w;
        int b2=(b0*(w-i)+b1*i)/w;
        gfx_fill_rect(x+i,y,1,h,(uint32_t)(r2<<16|g2<<8|b2));
    }
    int th2=font_atlas_glyph_h(TB_FONT_MD);
    int tw2=font_atlas_str_w(txt,TB_FONT_MD);
    font_atlas_draw_str(x+(w-tw2)/2,y+(h-th2)/2,txt,0xFFFFFF,0xFF000000u,TB_FONT_MD);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * POPUP: Bluetooth
 * ═══════════════════════════════════════════════════════════════════════════ */
#define BR_H    52
#define BP_W    72
#define BP_H    28
#define BT_BTN_H 36

static void draw_popup_bt(void){
    int ph=POP_HDR_H+8+g_bcnt*BR_H+12+BT_BTN_H+14;
    if(g_btscan_ticks>0) ph=POP_HDR_H+100+BT_BTN_H+16;
    else if(g_bcnt==0 && ph<POP_HDR_H+60+BT_BTN_H) ph=POP_HDR_H+60+BT_BTN_H;
    else if(ph<POP_HDR_H+90+BT_BTN_H+14)ph=POP_HDR_H+90+BT_BTN_H+14;
    popup_open_rect(TRAY_BT, POP_W, ph);
    popup_shell(loc(S_TB_BT));
    popup_header_icon(icon_bt);
    int px=g_prect.x, ry=g_prect.y+POP_HDR_H+8;

    if(g_btscan_ticks > 0){
        /* Bluetooth discovery: 3 expanding concentric rings + shimmer bar */
        int el2   = BTSCAN_TICKS - g_btscan_ticks;
        int cxb   = px + POP_W/2;
        int cby   = ry + 42;
        /* Rings expand outward in a 40-tick cycle, each ring offset by 13 ticks */
        int period = 40;
        int max_r  = 34;
        for(int r = 0; r < 3; r++){
            int phase_r = (el2 + r*13) % period;
            int radius  = phase_r * max_r / period;
            if(radius < 3) radius = 3;
            /* brightness fades as ring expands */
            int bright = 255 - phase_r * 220 / period;
            uint32_t cr = (uint32_t)(
                0xFF000000u |
                ((0x38 + (0xFF-0x38)*(255-bright)/255) << 16) |
                ((0xBD + (0xFF-0xBD)*(255-bright)/255) <<  8) |
                ((0xF8 + (0xFF-0xF8)*(255-bright)/255)));
            gfx_draw_ellipse(cxb, cby, radius, radius, cr);
        }
        /* solid centre dot */
        gfx_fill_ellipse(cxb, cby, 6, 6, 0x0EA5E9u);

        /* "Searching…" centered */
        int dot_ct2 = (el2 / 10) % 4;
        char btxt[16]; int bi = 0;
        const char *b0 = "Searching";
        while(b0[bi]){ btxt[bi]=b0[bi]; bi++; }
        for(int d = 0; d < dot_ct2; d++) btxt[bi++] = '.';
        btxt[bi] = 0;
        int btw = font_atlas_str_w(btxt, TB_FONT_MD);
        font_atlas_draw_str(px+(POP_W-btw)/2, cby+16,
                            btxt, 0x0EA5E9u, POP_BG, TB_FONT_MD);

        /* Bouncing shimmer bar (identical to WiFi) */
        int tkx2 = px + POP_PAD + 10;
        int tkw2 = POP_W - POP_PAD*2 - 20;
        int tky2 = cby + 36;
        int pw3  = tkw2 / 3;
        int trvl2= tkw2 - pw3;
        int half2= 24;
        int per2 = half2 * 2;
        int pos2 = el2 % per2;
        int off2 = (pos2 <= half2) ? pos2*trvl2/half2 : (per2-pos2)*trvl2/half2;
        gfx_fill_rect_rounded(tkx2, tky2, tkw2, 5, 2, 0xE0F2FEu);
        for(int i = 0; i < pw3; i++){
            int hp = pw3/2;
            int dist = (i < hp) ? i : pw3-1-i;
            int alp  = hp > 0 ? dist*255/hp : 255;
            int r2 = (0x38*alp + 0xB0*(255-alp))>>8;
            int g2 = (0xBD*alp + 0xD9*(255-alp))>>8;
            int b2 = (0xF8*alp + 0xFE*(255-alp))>>8;
            gfx_fill_rect(tkx2+off2+i, tky2, 1, 5,
                          (uint32_t)(r2<<16|g2<<8|b2));
        }
    } else if(g_bcnt==0){
        const char *bt_empty =
            !bt_has_adapter() ? "No Bluetooth adapter found." :
            g_btscanned       ? "No devices found."           :
                                "Press Scan to search.";
        { int mw=font_atlas_str_w(bt_empty,TB_FONT_MD);
          font_atlas_draw_str(px+(POP_W-mw)/2, ry+10, bt_empty, POP_TXT_HINT, POP_BG, TB_FONT_MD); }
    } else {
        for(int i=0;i<g_bcnt;i++){
            int paired=g_bdevs[i].paired;
            int hov=(i==g_bhov);
            if(hov) gfx_fill_rect(px+1,ry,POP_W-2,BR_H,POP_ROW_HOV);
            else     gfx_fill_rect(px+1,ry,POP_W-2,BR_H,POP_BG);
            icon_at(px+POP_PAD+10, ry+BR_H/2,
                    icon_bt, paired?COL_BLUE:POP_TXT_HINT);
            int ty2=ry+(BR_H-tgh()*2-4)/2;
            ts(px+POP_PAD+30, ty2,               g_bdevs[i].name, POP_TXT,     POP_BG);
            font_atlas_draw_str(px+POP_PAD+30, ty2+tgh()+3,
                                g_bdevs[i].type, POP_TXT_HINT, POP_BG, TB_FONT_SM);
            int bx2=px+POP_W-BP_W-POP_PAD, by=ry+(BR_H-BP_H)/2;
            if(paired){
                gfx_fill_rect_rounded(bx2,by,BP_W,BP_H,7,COL_OK_BG);
                gfx_draw_rect_rounded(bx2,by,BP_W,BP_H,7,COL_OK);
                tsc(bx2+BP_W/2, by+(BP_H-tgh())/2, "Paired", COL_OK_DK, COL_OK_BG);
            } else {
                gfx_fill_rect_rounded(bx2,by,BP_W,BP_H,7,POP_BTN_S_BG);
                gfx_draw_rect_rounded(bx2,by,BP_W,BP_H,7,POP_BTN_S_BDR);
                tsc(bx2+BP_W/2, by+(BP_H-tgh())/2, "Pair", POP_BTN_S_FG, POP_BTN_S_BG);
            }
            if(i<g_bcnt-1)
                gfx_fill_rect(px+POP_PAD,ry+BR_H-1,POP_W-POP_PAD*2,1,POP_SEP);
            ry+=BR_H;
        }
    }
    /* Scan button always at bottom */
    int scan_y = g_prect.y + g_prect.h - BT_BTN_H - 10;
    gfx_fill_rect(px+1, scan_y-8, POP_W-2, 1, POP_SEP);
    const char *bt_btn_lbl =
        !bt_has_adapter()  ? "No Adapter"  :
        g_btscan_ticks > 0 ? "Scanning..." :
        g_btscanned        ? "Scan Again"  : "Scan for Devices";
    pgradbtn_hov(px+POP_PAD, scan_y, POP_W-POP_PAD*2, BT_BTN_H, bt_btn_lbl, g_bscn_hov);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * POPUP: LAN
 * ═══════════════════════════════════════════════════════════════════════════ */
#define LC_H  74   /* adapter card height — extra row for Refresh button */
#define LT_H  34
#define LF_H  32

static const char *lan_flbl[5]={"IP Address","Subnet Mask","Gateway","DNS 1","DNS 2"};
static const char *lan_fph [5]={"192.168.1.100","255.255.255.0","192.168.1.1","8.8.8.8","8.8.4.4"};

static int lan_ph(void){
    int h=POP_HDR_H+8+LC_H+10+LT_H+10;
    if(g_lmode==LAN_IP_STATIC){
        int per = tgh() + 4 + LF_H + 12;  /* matches draw: label+gap+input+gap */
        h += 5*per + 8;
    } else {
        h += 40;
    }
    if(g_lcfg) h += tgh() + 8;
    h += LT_H + 18;
    return h;
}

static void draw_popup_lan(void){
    popup_open_rect(TRAY_LAN,POP_W,lan_ph());
    popup_shell(loc(S_TB_LAN));
    popup_header_icon(icon_lan);
    int px=g_prect.x, ry=g_prect.y+POP_HDR_H+8;

    /* Adapter status card */
    gfx_fill_rect_rounded(px+POP_PAD,ry,POP_W-POP_PAD*2,LC_H,8,POP_BG2);
    gfx_draw_rect_rounded(px+POP_PAD,ry,POP_W-POP_PAD*2,LC_H,8,POP_BDR);
    if(g_lhas){
        uint32_t dc=g_ladapter.link_up?COL_OK:POP_TXT_HINT;
        ie(px+POP_PAD+16, ry+LC_H/2, 5, 5, dc);
        gfx_draw_ellipse(px+POP_PAD+16, ry+LC_H/2, 7, 7, dc);
        ts(px+POP_PAD+28, ry+12, g_ladapter.iface, POP_TXT,     POP_BG2);
        font_atlas_draw_str(px+POP_PAD+28, ry+28,
                            g_ladapter.mac, POP_TXT_HINT, POP_BG2, TB_FONT_SM);
        if(g_ladapter.link_up){
            char spd[16]; tb_itoa(g_ladapter.speed_mbps,spd);
            char sl[20]; tb_scopy(sl,spd,16);
            int n=tb_slen(sl); sl[n]='M';sl[n+1]='b';sl[n+2]='p';sl[n+3]='s';sl[n+4]=0;
            int bw2=tsw(sl)+16;
            gfx_fill_rect_rounded(px+POP_W-POP_PAD-bw2,ry+(LC_H-tgh()-8)/2,
                                  bw2,tgh()+8,10,COL_OK_BG);
            gfx_draw_rect_rounded(px+POP_W-POP_PAD-bw2,ry+(LC_H-tgh()-8)/2,
                                  bw2,tgh()+8,10,COL_OK);
            tsc(px+POP_W-POP_PAD-bw2/2, ry+(LC_H-tgh())/2, sl, COL_OK_DK, COL_OK_BG);
        }
        /* Refresh button — bottom row of adapter card */
        { int rby=ry+LC_H-20;
          int rbw=tsw("Refresh")+20;
          uint32_t rbg  = g_lref_hov ? 0xEFF8FE : POP_BG2;
          uint32_t rbdr = g_lref_hov ? 0x0EA5E9 : POP_BDR;
          uint32_t rfg  = g_lref_hov ? 0x0EA5E9 : POP_TXT_DIM;
          gfx_fill_rect_rounded(px+POP_PAD+8, rby, rbw, 16, 4, rbg);
          gfx_draw_rect_rounded(px+POP_PAD+8, rby, rbw, 16, 4, rbdr);
          font_atlas_draw_str(px+POP_PAD+8+10, rby+(16-font_atlas_glyph_h(TB_FONT_SM))/2,
                              "Refresh", rfg, rbg, TB_FONT_SM); }
    } else {
        ts(px+POP_PAD+12,ry+(LC_H-tgh())/2,"No adapter found.",POP_TXT_HINT,POP_BG2);
    }
    ry+=LC_H+10;

    /* DHCP / Static IP toggle */
    int hw=(POP_W-POP_PAD*2-8)/2;
    const char *modes[2]={"DHCP (auto)","Static IP"};
    for(int i=0;i<2;i++){
        int sel=((int)g_lmode==i);
        int hov=(g_lhov==i&&!sel);
        int bx2=px+POP_PAD+i*(hw+8);
        uint32_t bg=sel?0xEFF8FE:(hov?0xF1F5F9:POP_BG2);
        uint32_t bdr=sel?0x0EA5E9:(hov?0x94A3B8:POP_BDR);
        uint32_t fg2=sel?0x0EA5E9:(hov?0x334155:POP_TXT_DIM);
        gfx_fill_rect_rounded(bx2,ry,hw,LT_H,7,bg);
        gfx_draw_rect_rounded(bx2,ry,hw,LT_H,7,bdr);
        tsc(bx2+hw/2,ry+(LT_H-tgh())/2,modes[i],fg2,bg);
    }
    ry+=LT_H+10;

    if(g_lmode==LAN_IP_DHCP){
        gfx_fill_rect_rounded(px+POP_PAD,ry,POP_W-POP_PAD*2,32,6,0xEFF8FE);
        gfx_draw_rect_rounded(px+POP_PAD,ry,POP_W-POP_PAD*2,32,6,0xBAE6FD);
        /* blue circle indicator (like a checkmark badge) */
        gfx_fill_ellipse(px+POP_PAD+18, ry+16, 7, 7, 0x0284C7);
        gfx_fill_ellipse(px+POP_PAD+18, ry+16, 4, 4, 0xEFF8FE);
        ts(px+POP_PAD+32,ry+(32-tgh())/2,"DHCP - IP assigned automatically.",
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

    if(g_lcfg){
        char ip_str[16]=""; lan_get_ip(ip_str,16);
        char msg[40]; tb_scopy(msg,"Applied: ",9);
        int ml=tb_slen(msg); tb_scopy(msg+ml,ip_str,16);
        ts(px+POP_PAD,ry,msg,COL_OK,POP_BG);
        ry+=tgh()+6;
    }
    pgradbtn_hov(px+POP_PAD, ry+4, POP_W-POP_PAD*2, LT_H,
                 g_lcfg?"Continue":"Apply", g_lbtn_hov);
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
    int tx=x+fw; if(tx<x+4)tx=x+4; if(tx>x+w-4)tx=x+w-4;
    gfx_fill_ellipse(tx,y+SV_H/2,8,8,0xFFFFFF);
    gfx_draw_ellipse(tx,y+SV_H/2,8,8,fill);
    gfx_fill_ellipse(tx,y+SV_H/2,4,4,fill);
    char vb[8]; tb_itoa(vol,vb);
    font_atlas_draw_str(tx+12,y+(SV_H-font_atlas_glyph_h(TB_FONT_SM))/2,
                        vb, POP_TXT_DIM, POP_BG, TB_FONT_SM);
}

/* ── Volume / Output popup ───────────────────────────────────────────── */
static int snd_ph_vol(void){
    int h=POP_HDR_H+8;
    h+=font_atlas_glyph_h(TB_FONT_SM)+8;   /* "Output" label     */
    h+=(g_ocnt>0?g_ocnt:1)*SR_H+14;        /* output rows + sep  */
    h+=font_atlas_glyph_h(TB_FONT_SM)+8;   /* "Volume" label     */
    h+=SV_H+12;                             /* vol slider         */
    return h;
}

static void draw_popup_vol(void){
    popup_open_rect(TRAY_VOL, SND_POP_W, snd_ph_vol());
    popup_shell(loc(S_TB_VOL));
    popup_header_icon(icon_vol_high);
    int px=g_prect.x, pw=g_prect.w, ry=g_prect.y+POP_HDR_H+8;

    font_atlas_draw_str(px+POP_PAD, ry, "Output", POP_TXT_HINT, POP_BG, TB_FONT_SM);
    ry+=font_atlas_glyph_h(TB_FONT_SM)+8;

    if(g_ocnt==0){
        font_atlas_draw_str(px+POP_PAD, ry+6, "No audio adapter found.",
                            POP_TXT_HINT, POP_BG, TB_FONT_SM);
        ry+=SR_H;
    } else {
        for(int i=0;i<g_ocnt;i++){
            int sel=(i==g_osel), hov=(i==g_shov&&!sel);
            uint32_t rbg=sel?0xF0F9FF:(hov?0xF8FAFC:POP_BG2);
            gfx_fill_rect_rounded(px+POP_PAD,ry+2,pw-POP_PAD*2,SR_H-4,7,rbg);
            if(sel) gfx_fill_rect(px+POP_PAD+2,ry+6,3,SR_H-12,0x0EA5E9);
            int lv=g_muted?0:g_vol>60?3:g_vol>20?2:1;
            const uint8_t *vm=(lv==0)?icon_vol_mute:(lv<=1)?icon_vol_low:icon_vol_high;
            icon_at(px+POP_PAD+20, ry+SR_H/2, vm, sel?0x0EA5E9:POP_TXT_HINT);
            ts(px+POP_PAD+36, ry+(SR_H-tgh())/2, g_outs[i].name, sel?0x0EA5E9:POP_TXT, rbg);
            ry+=SR_H;
        }
    }
    psep(ry); ry+=12;

    font_atlas_draw_str(px+POP_PAD, ry, "Volume", POP_TXT_HINT, POP_BG, TB_FONT_SM);
    ry+=font_atlas_glyph_h(TB_FONT_SM)+6;
    int mb_w=tsw(g_muted?"Muted":"On")+20;
    uint32_t mbg=g_muted?(g_smute_hov?0xFFE4E6:0xFFF1F2):(g_smute_hov?0xE2E8F0:POP_BG2);
    uint32_t mbdr=g_muted?0xF43F5E:(g_smute_hov?0x94A3B8:POP_BDR);
    uint32_t mfc=g_muted?0xF43F5E:(g_smute_hov?0x334155:POP_BTN_S_FG);
    gfx_fill_rect_rounded(px+POP_PAD,ry,mb_w,SV_H,SV_H/2,mbg);
    gfx_draw_rect_rounded(px+POP_PAD,ry,mb_w,SV_H,SV_H/2,mbdr);
    tsc(px+POP_PAD+mb_w/2,ry+(SV_H-tgh())/2,g_muted?"Muted":"On",mfc,mbg);
    int slx=px+POP_PAD+mb_w+10, slw=pw-POP_PAD*2-mb_w-10-40;
    draw_vol_bar(slx,ry,slw,g_vol,g_muted);
}

/* ── Microphone / Input popup ────────────────────────────────────────── */
static int snd_ph_mic(void){
    int h=POP_HDR_H+8;
    h+=font_atlas_glyph_h(TB_FONT_SM)+8;   /* "Input" label      */
    h+=(g_icnt>0?g_icnt:1)*SR_H+14;        /* input rows + sep   */
    h+=font_atlas_glyph_h(TB_FONT_SM)+8;   /* "Gain" label       */
    h+=SV_H+12;                             /* gain slider        */
    return h;
}

static void draw_popup_mic(void){
    popup_open_rect(TRAY_MIC, SND_POP_W, snd_ph_mic());
    popup_shell(loc(S_TB_MIC));
    popup_header_icon(icon_mic);
    int px=g_prect.x, pw=g_prect.w, ry=g_prect.y+POP_HDR_H+8;

    font_atlas_draw_str(px+POP_PAD, ry, "Input", POP_TXT_HINT, POP_BG, TB_FONT_SM);
    ry+=font_atlas_glyph_h(TB_FONT_SM)+8;

    if(g_icnt==0){
        font_atlas_draw_str(px+POP_PAD, ry+6, "No input devices found.",
                            POP_TXT_HINT, POP_BG, TB_FONT_SM);
        ry+=SR_H;
    } else {
        for(int i=0;i<g_icnt;i++){
            int sel=(i==g_isel), hov=(i==g_shov_in&&!sel);
            uint32_t rbg=sel?0xF0F9FF:(hov?0xF8FAFC:POP_BG2);
            gfx_fill_rect_rounded(px+POP_PAD,ry+2,pw-POP_PAD*2,SR_H-4,7,rbg);
            if(sel) gfx_fill_rect(px+POP_PAD+2,ry+6,3,SR_H-12,0x0EA5E9);
            icon_at(px+POP_PAD+20, ry+SR_H/2, icon_mic, sel?0x0EA5E9:POP_TXT_HINT);
            ts(px+POP_PAD+36, ry+(SR_H-tgh())/2, g_ins[i].name, sel?0x0EA5E9:POP_TXT, rbg);
            ry+=SR_H;
        }
    }
    psep(ry); ry+=12;

    font_atlas_draw_str(px+POP_PAD, ry, "Gain", POP_TXT_HINT, POP_BG, TB_FONT_SM);
    ry+=font_atlas_glyph_h(TB_FONT_SM)+6;
    icon_at(px+POP_PAD+10, ry+SV_H/2, icon_mic, POP_TXT_HINT);
    draw_vol_bar(px+POP_PAD+24, ry, pw-POP_PAD*2-24-40, g_micvol, 0);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * POPUP: Keyboard layout
 * ═══════════════════════════════════════════════════════════════════════════ */
static const struct{ const char *id, *name; } kl[4]={
    {"us","US QWERTY"},{"hu","HU QWERTZ"},{"de","DE QWERTZ"},{"fr","FR AZERTY"},
};

/* Width of ×/★ action buttons in kbd popup rows */
#define KBD_BTN_W   20

static void draw_popup_kbd(void){
    int rh = POP_ROW_H;
    int n_non = 4 - g_kb_nactive;  /* count of non-active layouts */
    int ph;
    if(g_kb_add_mode)
        ph = POP_HDR_H + n_non * rh + rh + 8;    /* non-active rows + Back */
    else
        ph = POP_HDR_H + g_kb_nactive * rh + (g_kb_nactive < 4 ? rh : 0) + 8;

    popup_open_rect(TRAY_KBD, KBD_POP_W, ph);
    popup_shell(g_kb_add_mode ? loc(S_TB_KBD_ADDTITLE) : loc(S_TB_KBD_TITLE));
    popup_header_icon(icon_kbd);
    int px = g_prect.x, ry = g_prect.y + POP_HDR_H + 4;

    if(!g_kb_add_mode){
        /* ── Normal mode: active layouts only ── */
        for(int i = 0; i < g_kb_nactive; i++){
            int ki  = g_kb_active[i];
            int cur = kbd_active_layout && tb_streq(kbd_active_layout->id, kl[ki].id);
            int def = (i == g_kb_default);
            int hov = (i == g_khov);
            uint32_t rbg = cur ? 0xEFF8FE : (hov ? POP_ROW_HOV : POP_BG);
            gfx_fill_rect(px+1, ry, KBD_POP_W-2, rh, rbg);
            if(cur) gfx_fill_rect(px+1, ry+(rh-20)/2, 3, 20, 0x0EA5E9);

            /* Layout code badge */
            char code[4]; code[0]=kl[ki].id[0]&~0x20;
            code[1]=kl[ki].id[1]?(kl[ki].id[1]&~0x20):0; code[2]=0;
            int bw=tsw(code)+12, bh=tgh()+6;
            uint32_t bbg=cur?0x0EA5E9:POP_BG2, bfg=cur?0xFFFFFF:POP_TXT_HINT;
            gfx_fill_rect_rounded(px+POP_PAD+5, ry+(rh-bh)/2, bw, bh, 4, bbg);
            tsc(px+POP_PAD+5+bw/2, ry+(rh-tgh())/2, code, bfg, bbg);

            /* Layout name */
            ts(px+POP_PAD+5+bw+8, ry+(rh-tgh())/2, kl[ki].name,
               cur ? 0x0EA5E9 : POP_TXT, rbg);

            /* Right-side buttons: [★] and optionally [×] */
            int bx = px + KBD_POP_W - POP_PAD;
            if(g_kb_nactive > 1){
                bx -= KBD_BTN_W;
                /* × remove */
                tsc(bx + KBD_BTN_W/2, ry+(rh-tgh())/2, "x", 0xEF4444, rbg);
            }
            bx -= KBD_BTN_W;
            /* ★ default (filled = this is default, dim = not) */
            tsc(bx + KBD_BTN_W/2, ry+(rh-tgh())/2, "*",
                def ? 0xF59E0B : POP_TXT_HINT, rbg);

            if(i < g_kb_nactive-1)
                gfx_fill_rect(px+POP_PAD, ry+rh-1, KBD_POP_W-POP_PAD*2, 1, POP_SEP);
            ry += rh;
        }

        /* "+ Add Language" row (only if fewer than 4 active) */
        if(g_kb_nactive < 4){
            int hov = (g_khov == g_kb_nactive);
            uint32_t rbg = hov ? POP_ROW_HOV : POP_BG;
            gfx_fill_rect(px+1, ry, KBD_POP_W-2, rh, rbg);
            gfx_fill_rect(px+POP_PAD, ry, KBD_POP_W-POP_PAD*2, 1, POP_SEP);
            tsc(px+KBD_POP_W/2, ry+(rh-tgh())/2, loc(S_TB_KBD_ADD), 0x0EA5E9, rbg);
        }
    } else {
        /* ── Add mode: non-active layouts ── */
        int j = 0;
        for(int ki = 0; ki < 4; ki++){
            int active = 0;
            for(int a = 0; a < g_kb_nactive; a++) if(g_kb_active[a]==ki){ active=1; break; }
            if(active) continue;

            int hov = (j == g_kb_add_hov);
            uint32_t rbg = hov ? POP_ROW_HOV : POP_BG;
            gfx_fill_rect(px+1, ry, KBD_POP_W-2, rh, rbg);

            char code[4]; code[0]=kl[ki].id[0]&~0x20;
            code[1]=kl[ki].id[1]?(kl[ki].id[1]&~0x20):0; code[2]=0;
            int bw=tsw(code)+12, bh=tgh()+6;
            gfx_fill_rect_rounded(px+POP_PAD, ry+(rh-bh)/2, bw, bh, 4, POP_BG2);
            tsc(px+POP_PAD+bw/2, ry+(rh-tgh())/2, code, POP_TXT_HINT, POP_BG2);
            ts(px+POP_PAD+bw+8, ry+(rh-tgh())/2, kl[ki].name, POP_TXT, rbg);

            if(j < n_non-1)
                gfx_fill_rect(px+POP_PAD, ry+rh-1, KBD_POP_W-POP_PAD*2, 1, POP_SEP);
            ry += rh;
            j++;
        }

        /* Back button */
        {
            int hov = (g_kb_add_hov == n_non);
            uint32_t rbg = hov ? POP_ROW_HOV : POP_BG;
            gfx_fill_rect(px+1, ry, KBD_POP_W-2, rh, rbg);
            gfx_fill_rect(px+POP_PAD, ry, KBD_POP_W-POP_PAD*2, 1, POP_SEP);
            tsc(px+KBD_POP_W/2, ry+(rh-tgh())/2, loc(S_TB_KBD_BACK), POP_TXT_HINT, rbg);
        }
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * POPUP: Calendar (clock click)
 * ═══════════════════════════════════════════════════════════════════════════ */
static int cal_days_in_month(int m, int y){
    static const int dim[12]={31,28,31,30,31,30,31,31,30,31,30,31};
    int d=dim[m-1];
    if(m==2&&((y%4==0&&y%100!=0)||y%400==0)) d=29;
    return d;
}
/* Returns 0=Mon..6=Sun */
static int cal_dow(int d, int m, int y){
    static const int t[]={0,3,2,5,0,3,5,1,4,6,2,4};
    if(m<3) y--;
    int dow=(y+y/4-y/100+y/400+t[m-1]+d)%7;
    return (dow+6)%7;
}
static const char *cal_mnames[12]={
    "January","February","March","April","May","June",
    "July","August","September","October","November","December"
};
static const char *cal_dnames[7]={"Mo","Tu","We","Th","Fr","Sa","Su"};

#define CAL_POP_W   286
#define CAL_CELL_W   37
#define CAL_CELL_H   28

static void draw_popup_clock(void){
    int ph = POP_HDR_H + 8 + 28 + 8 + 20 + 5 + 6*CAL_CELL_H + 10;
    popup_open_rect(TRAY_CLOCK, CAL_POP_W, ph);
    popup_shell(loc(S_TB_CLOCK));
    /* "CAL" text in badge */
    {
        int ico_x=g_prect.x+10, ico_y=g_prect.y+(POP_HDR_H-28)/2;
        int tw=font_atlas_str_w("CAL",TB_FONT_SM), th=font_atlas_glyph_h(TB_FONT_SM);
        font_atlas_draw_str(ico_x+(28-tw)/2, ico_y+(28-th)/2, "CAL", 0x0EA5E9, 0xEDF5FF, TB_FONT_SM);
    }
    int px=g_prect.x, ry=g_prect.y+POP_HDR_H+8;

    /* Month/Year nav row */
    int arw=26, arh=26;
    int prev_x=px+POP_PAD, next_x=px+CAL_POP_W-POP_PAD-arw;
    { uint32_t nb=g_cal_nav_hov==1?0xE0F2FE:POP_BG2, nd=g_cal_nav_hov==1?0x0EA5E9:POP_BDR;
      gfx_fill_rect_rounded(prev_x,ry,arw,arh,7,nb);
      gfx_draw_rect_rounded(prev_x,ry,arw,arh,7,nd);
      int tw=font_atlas_str_w("<",TB_FONT_MD), th=font_atlas_glyph_h(TB_FONT_MD);
      font_atlas_draw_str(prev_x+(arw-tw)/2, ry+(arh-th)/2, "<", POP_TXT, nb, TB_FONT_MD); }
    { uint32_t nb=g_cal_nav_hov==2?0xE0F2FE:POP_BG2, nd=g_cal_nav_hov==2?0x0EA5E9:POP_BDR;
      gfx_fill_rect_rounded(next_x,ry,arw,arh,7,nb);
      gfx_draw_rect_rounded(next_x,ry,arw,arh,7,nd);
      int tw=font_atlas_str_w(">",TB_FONT_MD), th=font_atlas_glyph_h(TB_FONT_MD);
      font_atlas_draw_str(next_x+(arw-tw)/2, ry+(arh-th)/2, ">", POP_TXT, nb, TB_FONT_MD); }
    /* Month Year label */
    char my_buf[32]; int p2=0;
    for(const char *s=cal_mnames[g_cal_m-1];*s;s++) my_buf[p2++]=*s;
    my_buf[p2++]=' ';
    char yr[8]; tb_itoa(g_cal_y,yr);
    for(int k=0;yr[k];k++) my_buf[p2++]=yr[k];
    my_buf[p2]=0;
    { int tw=font_atlas_str_w(my_buf,TB_FONT_LG), th=font_atlas_glyph_h(TB_FONT_LG);
      font_atlas_draw_str(px+(CAL_POP_W-tw)/2, ry+(arh-th)/2, my_buf, POP_TXT, 0xFFFFFF, TB_FONT_LG); }
    ry += arh + 8;

    /* Weekday header */
    for(int d=0;d<7;d++){
        int cx2=px+POP_PAD+d*CAL_CELL_W+CAL_CELL_W/2;
        int tw=font_atlas_str_w(cal_dnames[d],TB_FONT_SM);
        int th=font_atlas_glyph_h(TB_FONT_SM);
        uint32_t dc=(d>=5)?0xEF4444:POP_TXT_HINT;
        font_atlas_draw_str(cx2-tw/2, ry+(20-th)/2, cal_dnames[d], dc, 0xFFFFFF, TB_FONT_SM);
    }
    ry+=20;
    gfx_fill_rect(px+POP_PAD, ry, CAL_POP_W-POP_PAD*2, 1, POP_SEP);
    ry+=5;

    /* Day grid */
    int first_dow=cal_dow(1,g_cal_m,g_cal_y);
    int dim2=cal_days_in_month(g_cal_m,g_cal_y);
    int today_match=(g_cal_m==g_cmo&&g_cal_y==g_cy);
    int day = 1 - first_dow;
    for(int r=0;r<6;r++){
        for(int c=0;c<7;c++){
            if(day>=1 && day<=dim2){
                int dx=px+POP_PAD+c*CAL_CELL_W;
                int dy=ry+r*CAL_CELL_H;
                int is_today=(today_match&&day==g_cd);
                int is_sel  =(day==g_cal_sel_day&&!is_today);
                int is_hov  =(day==g_cal_hover_day&&!is_today&&!is_sel);
                int is_we   =(c>=5);
                if(is_today)
                    gfx_fill_rect_rounded(dx+2,dy+2,CAL_CELL_W-4,CAL_CELL_H-4,7,0x0EA5E9);
                else if(is_sel)
                    gfx_fill_rect_rounded(dx+2,dy+2,CAL_CELL_W-4,CAL_CELL_H-4,7,0xE0F2FE);
                else if(is_hov)
                    gfx_fill_rect_rounded(dx+2,dy+2,CAL_CELL_W-4,CAL_CELL_H-4,7,0xF1F5F9);
                char ds[4]; tb_itoa(day,ds);
                int tw=font_atlas_str_w(ds,TB_FONT_SM), th=font_atlas_glyph_h(TB_FONT_SM);
                uint32_t fg2=is_today?0xFFFFFF:(is_sel?0x0284C7:(is_we?0xEF4444:POP_TXT));
                uint32_t bg2=is_today?0x0EA5E9:(is_sel?0xE0F2FE:(is_hov?0xF1F5F9:0xFFFFFF));
                font_atlas_draw_str(dx+(CAL_CELL_W-tw)/2, dy+(CAL_CELL_H-th)/2, ds, fg2, bg2, TB_FONT_SM);
            }
            day++;
        }
        if(day > dim2+1) break;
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
    case POP_VOL:   draw_popup_vol();   break;
    case POP_MIC:   draw_popup_mic();   break;
    case POP_KBD:   draw_popup_kbd();   break;
    case POP_CLOCK: draw_popup_clock(); break;
    default: break;
    }
}

/* Draw popup then re-stamp the taskbar strip on top.
 * This creates the "slides out from behind the taskbar" effect.
 * Must be called inside tb_push/tb_pop. */
static void popup_and_bar(void){
    if(g_popup == POP_NONE) return;
    draw_active_popup();
    draw_taskbar_base();
    draw_clock();
    for(int i=0;i<(int)TRAY_CLOCK;i++) draw_tray_icon(i);
}

/* Clear the popup area, capped at TB_Y so the taskbar strip is never zeroed. */
static void popup_clear(void){
    int ey = g_prect.y - 4;
    int eh = TB_Y - ey;
    if(eh > 0) tb_clear_rect(g_prect.x-4, ey, g_prect.w+8, eh);
}

static pop_id_t tray_to_pop(tray_id_t t){
    switch(t){
    case TRAY_NOTIF:  return POP_NOTIF;
    case TRAY_VOL: return POP_VOL;
    case TRAY_MIC: return POP_MIC;
    case TRAY_KBD:    return POP_KBD;
    case TRAY_LAN:    return POP_LAN;
    case TRAY_WIFI:   return POP_WIFI;
    case TRAY_BT:     return POP_BT;
    case TRAY_CLOCK:  return POP_CLOCK;
    default:          return POP_NONE;
    }
}

static void fetch_lan(void){
    g_lhas=(lan_get_adapter(&g_ladapter)==0);
    g_lmode=LAN_IP_DHCP; g_lcfg=0;
    for(int i=0;i<5;i++){g_lf[i][0]=0;g_lflen[i]=0;}
}
static void fetch_sound(void){
    g_ocnt=sound_enum_outputs(g_outs,OUT_MAX); if(g_ocnt<0)g_ocnt=0;
    g_icnt=sound_enum_inputs(g_ins,IN_MAX);    if(g_icnt<0)g_icnt=0;
    g_osel=0; g_isel=0;
    for(int i=0;i<g_ocnt;i++) if(g_outs[i].is_default){g_osel=i;break;}
    for(int i=0;i<g_icnt;i++) if(g_ins[i].is_default){g_isel=i;break;}
    g_vol=sound_get_volume(); g_muted=sound_get_mute(); g_micvol=sound_get_mic_volume();
}

static void internal_open(pop_id_t p){
    if(g_popup!=POP_NONE){
        int ex = g_prect.x - 4;
        int ey = g_prect.y - 4;
        int ew = g_prect.w + 8;
        int eh = TB_Y - ey;  /* cap at taskbar top */
        if(eh > 0) tb_clear_rect(ex, ey, ew, eh);
        if(g_repaint_cb) g_repaint_cb(ex, ey, ew, eh);
    }
    g_popup=p;
    if(p==POP_WIFI){
        /* Reset state but do NOT auto-scan — user must press Scan */
        g_wcnt=0; g_wsel=-1; g_wpw[0]=0; g_wpwlen=0;
        g_wconn_ok=0; g_wconn_fail=0; g_wpw_foc=0; g_wscanned=0;
    }
    if(p==POP_BT){
        /* Reset state but do NOT auto-scan — user must press Scan */
        g_bcnt=0; g_btscanned=0;
    }
    if(p==POP_LAN)   fetch_lan();
    if(p==POP_VOL||p==POP_MIC) fetch_sound();
    if(p==POP_CLOCK) { g_cal_m=g_cmo; g_cal_y=g_cy; g_cal_hover_day=0; g_cal_sel_day=0; g_cal_nav_hov=0; }
    g_anim_frame = POP_ANIM_FRAMES;
    tb_push(); popup_and_bar(); tb_pop();
}

static void internal_close(void){
    if(g_popup==POP_NONE) return;
    int ex = g_prect.x - 4;
    int ey = g_prect.y - 4;
    int ew = g_prect.w + 8;
    int eh = TB_Y - ey;  /* cap at taskbar top — never zero the strip itself */
    g_popup = POP_NONE;
    g_anim_frame = 0;
    /* Reset all popup hover states and in-progress scans */
    g_whov=-1; g_wbtn_hov=0; g_wscan_ticks=0;
    g_bhov=-1; g_bscn_hov=0; g_btscan_ticks=0;
    g_khov=-1; g_kb_add_mode=0; g_kb_add_hov=-1;
    g_shov=-1; g_shov_in=-1; g_smute_hov=0;
    g_lhov=-1; g_lbtn_hov=0; g_lref_hov=0;
    if(eh > 0) tb_clear_rect(ex, ey, ew, eh);
    if(g_repaint_cb) g_repaint_cb(ex, ey, ew, eh);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Click handling inside a popup
 * ═══════════════════════════════════════════════════════════════════════════ */
static void handle_popup_click(int mx,int my){
    int px=g_prect.x,py=g_prect.y,pw=g_prect.w;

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
                tb_push(); popup_and_bar(); tb_pop(); return;
            }
            ry+=WR_H;
        }
        if(g_wsel>=0&&g_wnets[g_wsel].secured){
            ry+=tgh()+4+4;
            if(mx>=px+POP_PAD&&mx<px+pw-POP_PAD&&my>=ry&&my<ry+WPW_H){
                g_wpw_foc=1; tb_push(); popup_and_bar(); tb_pop(); return;
            }
            ry+=WPW_H+10;
        } else ry+=10;
        int bx=px+POP_PAD, bw=POP_W-POP_PAD*2;
        int br=py+wpop_h()-WBT_H-10;
        if(mx>=bx&&mx<bx+bw&&my>=br&&my<br+WBT_H){
            if(!wifi_has_adapter()) return; /* no hardware */
            if(g_wscan_ticks > 0) return;   /* already scanning */
            if(g_wconn_ok){ internal_close(); taskbar_draw(); return; }
            if(g_wscanned && g_wsel>=0){
                /* Connect to selected network */
                int r=wifi_connect(g_wnets[g_wsel].ssid,
                                   g_wnets[g_wsel].secured ? g_wpw : "");
                if(r==0){g_wconn_ok=1; g_icons[TRAY_WIFI].connected=1;}
                else     g_wconn_fail=1;
            } else {
                /* Kick off animated scan — result delivered via taskbar_tick() */
                g_wscan_ticks = WSCAN_TICKS;
                g_wcnt=0; g_wsel=-1; g_wconn_ok=0; g_wconn_fail=0;
                g_wpw[0]=0; g_wpwlen=0; g_wpw_foc=0;
                popup_clear();
            }
            tb_push(); popup_and_bar(); tb_pop(); return;
        }
        break;
    }

    case POP_BT: {
        /* Scan button */
        int scan_y = g_prect.y + g_prect.h - BT_BTN_H - 10;
        if(mx>=px+POP_PAD&&mx<px+pw-POP_PAD&&my>=scan_y&&my<scan_y+BT_BTN_H){
            if(!bt_has_adapter()) return;     /* no hardware */
            if(g_btscan_ticks > 0) return;   /* already scanning */
            g_btscan_ticks = BTSCAN_TICKS;
            g_bcnt = 0;
            popup_clear();
            tb_push(); popup_and_bar(); tb_pop(); return;
        }
        int ry=py+POP_HDR_H+8;
        for(int i=0;i<g_bcnt;i++){
            int bx2=px+pw-BP_W-POP_PAD, by=ry+(BR_H-BP_H)/2;
            if(mx>=bx2&&mx<bx2+BP_W&&my>=by&&my<by+BP_H){
                if(!g_bdevs[i].paired){
                    int r=bt_pair(g_bdevs[i].addr);
                    if(r==0){g_bdevs[i].paired=1;g_icons[TRAY_BT].connected=1;}
                    tb_push(); popup_and_bar(); tb_pop();
                }
                return;
            }
            ry+=BR_H;
        }
        break;
    }

    case POP_LAN: {
        /* Refresh button inside the adapter card */
        if(g_lhas){
            int card_y=py+POP_HDR_H+8;
            int rby=card_y+LC_H-20;
            int rbw=tsw("Refresh")+20;
            if(mx>=px+POP_PAD+8&&mx<px+POP_PAD+8+rbw&&my>=rby&&my<rby+16){
                fetch_lan();
                tb_push(); popup_and_bar(); tb_pop(); return;
            }
        }
        int ry=py+POP_HDR_H+8+LC_H+8;
        int hw=(pw-POP_PAD*2-8)/2;
        for(int i=0;i<2;i++){
            int bx2=px+POP_PAD+i*(hw+8);
            if(mx>=bx2&&mx<bx2+hw&&my>=ry&&my<ry+LT_H){
                g_lmode=(lan_ip_mode_t)i; g_lcfg=0;
                /* clear old (possibly larger) popup before redrawing at new size */
                popup_clear();
                tb_push(); popup_and_bar(); tb_pop(); return;
            }
        }
        ry+=LT_H+8;
        if(g_lmode==LAN_IP_STATIC){
            for(int i=0;i<5;i++){
                int ffy=ry+tgh()+2;
                if(mx>=px+POP_PAD&&mx<px+pw-POP_PAD&&my>=ffy&&my<ffy+LF_H){
                    g_lffoc=i; tb_push(); popup_and_bar(); tb_pop(); return;
                }
                ry+=tgh()+2+LF_H+10;
            }
        } else ry+=36;
        int bw=tsw(g_lcfg?"Continue":"Apply")+24;
        if(mx>=px+pw-POP_PAD-bw&&mx<px+pw-POP_PAD&&my>=ry+4&&my<ry+4+LT_H){
            if(g_lcfg){internal_close();taskbar_draw();return;}
            lan_static_cfg_t sc;
            tb_scopy(sc.ip,      g_lf[0], 16);
            tb_scopy(sc.mask,    g_lf[1], 16);
            tb_scopy(sc.gateway, g_lf[2], 16);
            tb_scopy(sc.dns1,    g_lf[3], 16);
            tb_scopy(sc.dns2,    g_lf[4], 16);
            int r=(g_lmode==LAN_IP_DHCP)?lan_configure(LAN_IP_DHCP,0)
                                        :lan_configure(LAN_IP_STATIC,&sc);
            if(r==0){g_lcfg=1;g_icons[TRAY_LAN].connected=1;}
            tb_push(); popup_and_bar(); tb_pop();
        }
        break;
    }

    case POP_VOL: {
        /* Output device rows */
        int ry=py+POP_HDR_H+8+tgh()+6;
        for(int i=0;i<g_ocnt;i++){
            if(mx>=px&&mx<px+pw&&my>=ry&&my<ry+SR_H){
                if(i!=g_osel){g_osel=i;sound_set_output(g_outs[i].id);tb_push();popup_and_bar();tb_pop();}
                return;
            }
            ry+=SR_H;
        }
        ry+=(g_ocnt==0?SR_H:0)+12+tgh()+4;
        /* Mute toggle */
        int mb_w=tsw(g_muted?"Muted":"On")+18;
        if(mx>=px+POP_PAD&&mx<px+POP_PAD+mb_w&&my>=ry&&my<ry+SV_H){
            g_muted=!g_muted;sound_set_mute(g_muted);
            tb_push();popup_and_bar();tb_pop();return;
        }
        /* Volume slider */
        int slx=px+POP_PAD+mb_w+8, slw=g_prect.w-POP_PAD*2-mb_w-8-36;
        if(mx>=slx&&mx<slx+slw&&my>=ry-4&&my<ry+SV_H+4){
            g_vol=(mx-slx)*100/slw; if(g_vol<0)g_vol=0;if(g_vol>100)g_vol=100;
            sound_set_volume(g_vol);g_vdrag=1;
            tb_push();popup_and_bar();tb_pop();
        }
        break;
    }

    case POP_MIC: {
        /* Input device rows */
        int ry=py+POP_HDR_H+8+tgh()+6;
        for(int i=0;i<g_icnt;i++){
            if(mx>=px+POP_PAD&&mx<px+pw-POP_PAD&&my>=ry&&my<ry+SR_H){
                if(i!=g_isel){g_isel=i;sound_set_input(g_ins[i].id);tb_push();popup_and_bar();tb_pop();}
                return;
            }
            ry+=SR_H;
        }
        ry+=(g_icnt==0?SR_H:0)+12+tgh()+4;
        /* Mic gain slider */
        int mic_slx=px+POP_PAD+24, mic_slw=pw-POP_PAD*2-24-40;
        if(mx>=mic_slx&&mx<mic_slx+mic_slw&&my>=ry-4&&my<ry+SV_H+4){
            g_micvol=(mx-mic_slx)*100/mic_slw;
            if(g_micvol<0)g_micvol=0;
            if(g_micvol>100)g_micvol=100;
            sound_set_mic_volume(g_micvol); g_mdrag=1;
            tb_push();popup_and_bar();tb_pop();
        }
        break;
    }

    case POP_KBD: {
        int ry = py + POP_HDR_H + 4;
        if(!g_kb_add_mode){
            /* Normal mode: active layout rows */
            for(int i = 0; i < g_kb_nactive; i++){
                if(my>=ry && my<ry+POP_ROW_H && mx>=px && mx<px+KBD_POP_W){
                    int ki = g_kb_active[i];
                    /* Check right-side buttons */
                    int bx = px + KBD_POP_W - POP_PAD;
                    if(g_kb_nactive > 1){
                        bx -= KBD_BTN_W;
                        if(mx >= bx && mx < bx+KBD_BTN_W){
                            /* × — remove this layout */
                            for(int a=i; a<g_kb_nactive-1; a++) g_kb_active[a]=g_kb_active[a+1];
                            g_kb_active[--g_kb_nactive]=-1;
                            if(g_kb_default >= g_kb_nactive) g_kb_default=0;
                            /* if active layout was removed, switch to default */
                            if(kbd_active_layout && tb_streq(kbd_active_layout->id, kl[ki].id))
                                kbd_set_layout(kl[g_kb_active[g_kb_default]].id);
                            g_khov=-1;
                            /* Erase old popup before size change */
                            { int ex=g_prect.x-4,ey=g_prect.y-4,ew=g_prect.w+8,eh=TB_Y-ey;
                              if(eh>0){ tb_clear_rect(ex,ey,ew,eh);
                                        if(g_repaint_cb) g_repaint_cb(ex,ey,ew,eh); } }
                            tb_push(); popup_and_bar(); tb_pop(); return;
                        }
                    }
                    bx -= KBD_BTN_W;
                    if(mx >= bx && mx < bx+KBD_BTN_W){
                        /* ★ — set as default */
                        g_kb_default = i;
                        tb_push(); popup_and_bar(); tb_pop(); return;
                    }
                    /* Row click: activate layout */
                    kbd_set_layout(kl[ki].id);
                    tb_push(); popup_and_bar(); tb_pop(); return;
                }
                ry += POP_ROW_H;
            }
            /* "+ Add Language" row */
            if(g_kb_nactive < 4){
                if(my>=ry && my<ry+POP_ROW_H && mx>=px && mx<px+KBD_POP_W){
                    /* Erase old popup before size change */
                    { int ex=g_prect.x-4,ey=g_prect.y-4,ew=g_prect.w+8,eh=TB_Y-ey;
                      if(eh>0){ tb_clear_rect(ex,ey,ew,eh);
                                if(g_repaint_cb) g_repaint_cb(ex,ey,ew,eh); } }
                    g_kb_add_mode=1; g_kb_add_hov=-1;
                    tb_push(); popup_and_bar(); tb_pop(); return;
                }
            }
        } else {
            /* Add mode: non-active layout rows */
            int j = 0;
            for(int ki = 0; ki < 4; ki++){
                int act=0;
                for(int a=0; a<g_kb_nactive; a++) if(g_kb_active[a]==ki){ act=1; break; }
                if(act) continue;
                if(my>=ry && my<ry+POP_ROW_H && mx>=px && mx<px+KBD_POP_W){
                    if(g_kb_nactive < 4) g_kb_active[g_kb_nactive++]=ki;
                    /* Erase old (taller) popup before shrinking */
                    { int ex=g_prect.x-4,ey=g_prect.y-4,ew=g_prect.w+8,eh=TB_Y-ey;
                      if(eh>0){ tb_clear_rect(ex,ey,ew,eh);
                                if(g_repaint_cb) g_repaint_cb(ex,ey,ew,eh); } }
                    g_kb_add_mode=0; g_kb_add_hov=-1; g_khov=-1;
                    tb_push(); popup_and_bar(); tb_pop(); return;
                }
                ry += POP_ROW_H; j++;
            }
            /* Back button */
            if(my>=ry && my<ry+POP_ROW_H && mx>=px && mx<px+KBD_POP_W){
                /* Erase old (taller) popup before shrinking */
                { int ex=g_prect.x-4,ey=g_prect.y-4,ew=g_prect.w+8,eh=TB_Y-ey;
                  if(eh>0){ tb_clear_rect(ex,ey,ew,eh);
                            if(g_repaint_cb) g_repaint_cb(ex,ey,ew,eh); } }
                g_kb_add_mode=0; g_kb_add_hov=-1;
                tb_push(); popup_and_bar(); tb_pop(); return;
            }
        }
        break;
    }

    case POP_CLOCK: {
        /* Prev / Next month navigation buttons */
        int nav_y = py + POP_HDR_H + 8;
        int arw = 26;
        int prev_x = px + POP_PAD;
        int next_x = px + CAL_POP_W - POP_PAD - arw;
        if(mx>=prev_x&&mx<prev_x+arw&&my>=nav_y&&my<nav_y+arw){
            if(--g_cal_m < 1){ g_cal_m=12; g_cal_y--; }
            g_cal_hover_day=0; g_cal_sel_day=0;
            popup_clear();
            tb_push(); popup_and_bar(); tb_pop(); return;
        }
        if(mx>=next_x&&mx<next_x+arw&&my>=nav_y&&my<nav_y+arw){
            if(++g_cal_m > 12){ g_cal_m=1; g_cal_y++; }
            g_cal_hover_day=0; g_cal_sel_day=0;
            popup_clear();
            tb_push(); popup_and_bar(); tb_pop(); return;
        }
        /* Day cell click — select day (visual only) */
        {
            int grid_y = nav_y + 26 + 8 + 20 + 5;
            int first_dow = cal_dow(1,g_cal_m,g_cal_y);
            int dim2 = cal_days_in_month(g_cal_m,g_cal_y);
            for(int r=0;r<6;r++){
                for(int c=0;c<7;c++){
                    int day=(1-first_dow)+r*7+c;
                    if(day>=1&&day<=dim2){
                        int dx=px+POP_PAD+c*CAL_CELL_W;
                        int dy=grid_y+r*CAL_CELL_H;
                        if(mx>=dx&&mx<dx+CAL_CELL_W&&my>=dy&&my<dy+CAL_CELL_H){
                            g_cal_sel_day=day;
                            tb_push(); popup_and_bar(); tb_pop(); return;
                        }
                    }
                }
                if((1-first_dow)+(r+1)*7 > dim2+1) break;
            }
        }
        break;
    }

    default: break;
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Mouse callbacks
 * ═══════════════════════════════════════════════════════════════════════════ */
static void on_click(int mx,int my,uint8_t btns){
    if(!(btns&1)) return;

    if(g_popup!=POP_NONE&&
       mx>=g_prect.x&&mx<g_prect.x+g_prect.w&&
       my>=g_prect.y&&my<g_prect.y+g_prect.h){
        handle_popup_click(mx,my); return;
    }

    if(g_popup!=POP_NONE){
        for(int i=0;i<(int)TRAY_COUNT;i++){
            if(tray_to_pop((tray_id_t)i)==g_popup&&rect_hit(&g_icons[i].rect,mx,my)){
                internal_close(); taskbar_draw(); return;
            }
        }
        internal_close(); taskbar_draw(); return;
    }

    for(int i=0;i<(int)TRAY_COUNT;i++){
        if(rect_hit(&g_icons[i].rect,mx,my)){
            pop_id_t p=tray_to_pop((tray_id_t)i);
            if(p==POP_VOL&&g_ocnt==0) return;
            if(p==POP_MIC&&g_icnt==0) return;
            if(p!=POP_NONE){ internal_open(p); tb_push(); draw_tray_icon(i); tb_pop(); }
            return;
        }
    }
}

static void on_move(int mx,int my,uint8_t btns){
    if(g_popup==POP_VOL&&g_vdrag&&(btns&1)){
        int mb_w=tsw(g_muted?"Muted":"On")+18;
        int slx=g_prect.x+POP_PAD+mb_w+8;
        int slw=g_prect.w-POP_PAD*2-mb_w-8-36;
        int nv=(mx-slx)*100/slw; if(nv<0)nv=0;if(nv>100)nv=100;
        if(nv!=g_vol){g_vol=nv;sound_set_volume(g_vol);tb_push();popup_and_bar();tb_pop();}
        return;
    }
    if(g_popup==POP_MIC&&g_mdrag&&(btns&1)){
        int mic_slx=g_prect.x+POP_PAD+24;
        int mic_slw=g_prect.w-POP_PAD*2-24-40;
        int nv=(mx-mic_slx)*100/mic_slw; if(nv<0)nv=0;if(nv>100)nv=100;
        if(nv!=g_micvol){g_micvol=nv;sound_set_mic_volume(g_micvol);tb_push();popup_and_bar();tb_pop();}
        return;
    }
    if(!(btns&1)){g_vdrag=0;g_mdrag=0;}

    /* Calendar popup: track hovered nav buttons and day cells */
    if(g_popup==POP_CLOCK){
        int pxc=g_prect.x, pyc=g_prect.y;
        int nav_yc=pyc+POP_HDR_H+8;
        int grid_yc=nav_yc+26+8+20+5;
        int arw=26;
        int prev_xc=pxc+POP_PAD, next_xc=pxc+CAL_POP_W-POP_PAD-arw;
        int new_nav=0;
        if(mx>=prev_xc&&mx<prev_xc+arw&&my>=nav_yc&&my<nav_yc+arw) new_nav=1;
        if(mx>=next_xc&&mx<next_xc+arw&&my>=nav_yc&&my<nav_yc+arw) new_nav=2;
        int first_dow=cal_dow(1,g_cal_m,g_cal_y);
        int dim2=cal_days_in_month(g_cal_m,g_cal_y);
        int new_hov=0;
        for(int r=0;r<6&&!new_hov;r++){
            for(int c=0;c<7&&!new_hov;c++){
                int day=(1-first_dow)+r*7+c;
                if(day>=1&&day<=dim2){
                    int dx=pxc+POP_PAD+c*CAL_CELL_W;
                    int dy=grid_yc+r*CAL_CELL_H;
                    if(mx>=dx&&mx<dx+CAL_CELL_W&&my>=dy&&my<dy+CAL_CELL_H)
                        new_hov=day;
                }
            }
            if((1-first_dow)+(r+1)*7>dim2+1) break;
        }
        if(new_hov!=g_cal_hover_day||new_nav!=g_cal_nav_hov){
            g_cal_hover_day=new_hov; g_cal_nav_hov=new_nav;
            tb_push(); popup_and_bar(); tb_pop();
        }
        return;
    }

    /* Wi-Fi popup hover */
    if(g_popup==POP_WIFI){
        int ry2=g_prect.y+POP_HDR_H+8;
        int new_wh=-1, new_wb=0;
        for(int i=0;i<g_wcnt;i++){
            if(my>=ry2&&my<ry2+WR_H&&mx>=g_prect.x&&mx<g_prect.x+POP_W) new_wh=i;
            ry2+=WR_H;
        }
        int br2=g_prect.y+wpop_h()-WBT_H-10;
        if(my>=br2&&my<br2+WBT_H&&mx>=g_prect.x+POP_PAD&&mx<g_prect.x+POP_W-POP_PAD)
            new_wb=1;
        if(new_wh!=g_whov||new_wb!=g_wbtn_hov){
            g_whov=new_wh; g_wbtn_hov=new_wb;
            tb_push(); popup_and_bar(); tb_pop();
        }
        goto tray_hover;
    }

    /* BT popup hover */
    if(g_popup==POP_BT){
        int ry2=g_prect.y+POP_HDR_H+8;
        int new_bh=-1, new_bs=0;
        for(int i=0;i<g_bcnt;i++){
            if(my>=ry2&&my<ry2+BR_H&&mx>=g_prect.x&&mx<g_prect.x+POP_W) new_bh=i;
            ry2+=BR_H;
        }
        int scan_y2=g_prect.y+g_prect.h-BT_BTN_H-10;
        if(my>=scan_y2&&my<scan_y2+BT_BTN_H&&mx>=g_prect.x+POP_PAD&&mx<g_prect.x+POP_W-POP_PAD)
            new_bs=1;
        if(new_bh!=g_bhov||new_bs!=g_bscn_hov){
            g_bhov=new_bh; g_bscn_hov=new_bs;
            tb_push(); popup_and_bar(); tb_pop();
        }
        goto tray_hover;
    }

    /* KBD popup hover */
    if(g_popup==POP_KBD){
        int ry2=g_prect.y+POP_HDR_H+4;
        if(!g_kb_add_mode){
            int new_kh=-1;
            for(int i=0;i<g_kb_nactive;i++){
                if(my>=ry2&&my<ry2+POP_ROW_H&&mx>=g_prect.x&&mx<g_prect.x+KBD_POP_W) new_kh=i;
                ry2+=POP_ROW_H;
            }
            /* "+ Add Language" row */
            if(g_kb_nactive<4&&my>=ry2&&my<ry2+POP_ROW_H&&mx>=g_prect.x&&mx<g_prect.x+KBD_POP_W)
                new_kh=g_kb_nactive;
            if(new_kh!=g_khov){ g_khov=new_kh; tb_push(); popup_and_bar(); tb_pop(); }
        } else {
            int n_non=4-g_kb_nactive, new_ah=-1, j=0;
            for(int ki=0;ki<4;ki++){
                int act=0;
                for(int a=0;a<g_kb_nactive;a++) if(g_kb_active[a]==ki){ act=1; break; }
                if(act) continue;
                if(my>=ry2&&my<ry2+POP_ROW_H&&mx>=g_prect.x&&mx<g_prect.x+KBD_POP_W) new_ah=j;
                ry2+=POP_ROW_H; j++;
            }
            /* Back button */
            if(my>=ry2&&my<ry2+POP_ROW_H&&mx>=g_prect.x&&mx<g_prect.x+KBD_POP_W) new_ah=n_non;
            if(new_ah!=g_kb_add_hov){ g_kb_add_hov=new_ah; tb_push(); popup_and_bar(); tb_pop(); }
        }
        goto tray_hover;
    }

    /* Volume popup hover */
    if(g_popup==POP_VOL){
        int ry2=g_prect.y+POP_HDR_H+8+font_atlas_glyph_h(TB_FONT_SM)+8;
        int new_sh=-1, new_sm=0;
        for(int i=0;i<g_ocnt;i++){
            if(my>=ry2&&my<ry2+SR_H&&mx>=g_prect.x+POP_PAD&&mx<g_prect.x+g_prect.w-POP_PAD)
                new_sh=i;
            ry2+=SR_H;
        }
        ry2+=(g_ocnt==0?SR_H:0)+12+font_atlas_glyph_h(TB_FONT_SM)+6;
        int mb_w2=tsw(g_muted?"Muted":"On")+20;
        if(my>=ry2&&my<ry2+SV_H&&mx>=g_prect.x+POP_PAD&&mx<g_prect.x+POP_PAD+mb_w2)
            new_sm=1;
        if(new_sh!=g_shov||new_sm!=g_smute_hov){
            g_shov=new_sh; g_smute_hov=new_sm;
            tb_push(); popup_and_bar(); tb_pop();
        }
        goto tray_hover;
    }

    /* Microphone popup hover */
    if(g_popup==POP_MIC){
        int ry2=g_prect.y+POP_HDR_H+8+font_atlas_glyph_h(TB_FONT_SM)+8;
        int new_shi=-1;
        for(int i=0;i<g_icnt;i++){
            if(my>=ry2&&my<ry2+SR_H&&mx>=g_prect.x+POP_PAD&&mx<g_prect.x+g_prect.w-POP_PAD)
                new_shi=i;
            ry2+=SR_H;
        }
        if(new_shi!=g_shov_in){
            g_shov_in=new_shi;
            tb_push(); popup_and_bar(); tb_pop();
        }
        goto tray_hover;
    }

    /* LAN popup hover */
    if(g_popup==POP_LAN){
        int ry2=g_prect.y+POP_HDR_H+8+LC_H+10;
        int hw2=(POP_W-POP_PAD*2-8)/2;
        int new_lh=-1, new_lb=0;
        for(int i=0;i<2;i++){
            int bx2=g_prect.x+POP_PAD+i*(hw2+8);
            if(my>=ry2&&my<ry2+LT_H&&mx>=bx2&&mx<bx2+hw2) new_lh=i;
        }
        /* Apply/Continue button: at bottom of popup */
        int btn_y=g_prect.y+lan_ph()-LT_H-14;
        if(my>=btn_y+4&&my<btn_y+4+LT_H&&mx>=g_prect.x+POP_PAD&&mx<g_prect.x+POP_W-POP_PAD)
            new_lb=1;
        /* Refresh button hover */
        int new_lr=0;
        if(g_lhas){
            int card_y2=g_prect.y+POP_HDR_H+8;
            int rby2=card_y2+LC_H-20;
            int rbw2=tsw("Refresh")+20;
            if(my>=rby2&&my<rby2+16&&mx>=g_prect.x+POP_PAD+8&&mx<g_prect.x+POP_PAD+8+rbw2)
                new_lr=1;
        }
        if(new_lh!=g_lhov||new_lb!=g_lbtn_hov||new_lr!=g_lref_hov){
            g_lhov=new_lh; g_lbtn_hov=new_lb; g_lref_hov=new_lr;
            tb_push(); popup_and_bar(); tb_pop();
        }
        goto tray_hover;
    }

tray_hover:;
    for(int i=0;i<(int)TRAY_COUNT;i++){
        int h=rect_hit(&g_icons[i].rect,mx,my);
        if(h!=g_icons[i].hovered){
            g_icons[i].hovered=h;
            tb_push();
            if(i==(int)TRAY_CLOCK) draw_clock();
            else draw_tray_icon(i);
            tb_pop();
        }
    }
    (void)my;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Public API
 * ═══════════════════════════════════════════════════════════════════════════ */

int taskbar_init(void){
    g_sw = (int)fb_get_width();
    g_sh = (int)fb_get_height();

    font_atlas_init(TB_FONT_DATE);
    font_atlas_init(TB_FONT_SM);
    font_atlas_init(TB_FONT_MD);
    font_atlas_init(TB_FONT_LG);
    font_atlas_init(TB_FONT_CK);

    wifi_init(); bt_init(); lan_init(); sound_init(); ata_init();
    fetch_sound();   /* populate g_ocnt / g_icnt before connected flags */
    fetch_lan();     /* populate g_lhas / g_ladapter before connected flag */

    g_icons[TRAY_LAN].connected  = (g_lhas && g_ladapter.link_up);
    g_icons[TRAY_WIFI].connected = (wifi_status() == WIFI_CONNECTED);
    g_icons[TRAY_BT].connected   = 0;
    g_icons[TRAY_VOL].connected  = (g_ocnt > 0);
    g_icons[TRAY_MIC].connected  = (g_icnt > 0);

    g_vol    = sound_get_volume();
    g_muted  = sound_get_mute();
    g_micvol = sound_get_mic_volume();

    layout_icons();
    mouse_set_move_cb(on_move);
    /* on_click is driven exclusively through taskbar_handle_mouse()
     * (called by both the desktop loop and the wizard pages) so that
     * rising-edge detection is always applied.  Registering it as an
     * ISR callback as well would cause a double-fire: ISR opens the
     * popup, then taskbar_handle_mouse sees btn=1 and closes it.    */

    /* Allocate off-screen surface: covers taskbar strip + popup area above it */
    int surf_y = g_sh - TASKBAR_H - TB_SURF_EXTRA;
    if (surf_y < 0) surf_y = 0;
    int surf_h = g_sh - surf_y;
    g_tb_surface = surface_create(0, surf_y, g_sw, surf_h, 100, BLEND_ALPHA);
    if (!g_tb_surface)
        serial_puts("[Taskbar] Warning: surface alloc failed, drawing direct to FB.\n");

    /* Seed clock baseline so taskbar_tick() starts advancing from default time. */
    g_time_tick_base = tick_count;
    g_time_min_base  = g_ch * 60 + g_cm;   /* default 12:00 → 720 */

    serial_puts("[Taskbar] Initialized (v3, font_atlas anti-aliased TTF)\n");
    return 0;
}

/*
 * taskbar_apply_user_config
 * ─────────────────────────
 * Called by boot_flow.c immediately after setup_wizard_run() returns.
 */
void taskbar_apply_user_config(const wz_config_t *cfg){
    if(!cfg) return;

    g_ch  = cfg->hour;
    g_cm  = cfg->minute;
    g_cd  = cfg->day;
    g_cmo = cfg->month;
    g_cy  = cfg->year;
    /* Record tick baseline so taskbar_tick() can auto-advance the clock. */
    g_time_tick_base = tick_count;
    g_time_min_base  = cfg->hour * 60 + cfg->minute;

    /* Refresh LAN connected state after wizard may have configured it */
    g_icons[TRAY_LAN].connected = (lan_status() == LAN_CONNECTED);

    tb_push();
    draw_clock();
    draw_tray_icon(TRAY_KBD);
    draw_tray_icon(TRAY_LAN);
    tb_pop();

    serial_puts("[Taskbar] Config applied from wizard.\n");
}

/*
 * taskbar_set_time
 * ────────────────
 * Lightweight update called from the RTC / PIT tick handler.
 */
void taskbar_set_time(int hour, int minute, int day, int month, int year){
    g_ch=hour; g_cm=minute; g_cd=day; g_cmo=month; g_cy=year;
    /* Record baseline so taskbar_tick() can auto-advance the clock. */
    g_time_tick_base = tick_count;
    g_time_min_base  = hour * 60 + minute;
    tb_push(); draw_clock(); tb_pop();
}

void taskbar_draw(void){
    tb_push();
    if(g_popup!=POP_NONE) draw_active_popup();  /* popup first — behind bar */
    draw_taskbar_base();                          /* bar on top covers popup bottom */
    draw_clock();
    for(int i=0;i<(int)TRAY_CLOCK;i++) draw_tray_icon(i);
    tb_pop();
}

void taskbar_tick(void){
    /* ── Popup open animation (slide-up) ──────────────────────────────────── */
    if(g_anim_frame > 0 && g_popup != POP_NONE){
        /* clear from 100px above popup down to taskbar top — never into the strip */
        int _cy = g_prect.y - 100;
        int _ch = TB_Y - _cy;   /* stop at taskbar top, not into it */
        if(_ch > 0) tb_clear_rect(g_prect.x-6, _cy, g_prect.w+12, _ch);
        g_anim_frame--;
        tb_push(); popup_and_bar(); tb_pop();
    }

    /* ── Wi-Fi async scan completion ──────────────────────────────────────── */
    if(g_wscan_ticks > 0 && g_popup == POP_WIFI){
        g_wscan_ticks--;
        if(g_wscan_ticks == 0){
            g_wcnt = wifi_scan(g_wnets, WIFI_MAX);
            if(g_wcnt < 0) g_wcnt = 0;
            g_wscanned = 1;
            popup_clear();
        }
        tb_push(); popup_and_bar(); tb_pop();
    }

    /* ── BT async scan completion ──────────────────────────────────────────── */
    if(g_btscan_ticks > 0 && g_popup == POP_BT){
        g_btscan_ticks--;
        if(g_btscan_ticks == 0){
            g_bcnt = bt_scan(g_bdevs, BT_MAX);
            if(g_bcnt < 0) g_bcnt = 0;
            g_btscanned = 1;
            popup_clear();
        }
        tb_push(); popup_and_bar(); tb_pop();
    }

    /* ── Status polling + clock update ────────────────────────────────────── */
    /* Re-read live link state from hardware */
    { lan_adapter_t _la; if(lan_get_adapter(&_la)==0) g_ladapter=_la; }
    int lc=(g_lhas && g_ladapter.link_up);
    int wc=(wifi_status()==WIFI_CONNECTED);
    int dirty=0;
    if(lc != g_icons[TRAY_LAN].connected){
        g_icons[TRAY_LAN].connected=lc; dirty=1;
    }
    if(wc != g_icons[TRAY_WIFI].connected){
        g_icons[TRAY_WIFI].connected=wc; dirty=1;
    }
    /* Auto-advance clock from elapsed PIT ticks (100 Hz → 6000 ticks/min).
     * Only runs if taskbar_set_time() has been called at least once. */
    if (g_time_tick_base > 0 || g_time_min_base > 0) {
        uint64_t elapsed_ticks = tick_count - g_time_tick_base;
        int elapsed_min = (int)(elapsed_ticks / 6000);   /* 100 Hz × 60 s */
        int total_min   = g_time_min_base + elapsed_min;
        int new_h = (total_min / 60) % 24;
        int new_m = total_min % 60;
        if (new_h != g_ch || new_m != g_cm) {
            g_ch = new_h;
            g_cm = new_m;
            dirty = 1;
        }
    }
    /* Also redraw if set externally (e.g. RTC update). */
    static int s_ch = -1, s_cm = -1;
    if (g_ch != s_ch || g_cm != s_cm) { s_ch = g_ch; s_cm = g_cm; dirty = 1; }

    if (!dirty) return;

    tb_push();
    draw_tray_icon(TRAY_LAN);
    draw_tray_icon(TRAY_WIFI);
    draw_clock();
    tb_pop();
}

void taskbar_handle_mouse(int x,int y,uint8_t buttons){
    static uint8_t prev=0;
    if((buttons&1)&&!(prev&1)) on_click(x,y,buttons);  /* rising edge only */
    on_move(x,y,buttons);                               /* always, for drag  */
    prev=buttons;
}

void taskbar_handle_key(int c){
    if(g_popup==POP_NONE) return;

    if(g_popup==POP_WIFI&&g_wpw_foc){
        if(c=='\r'||c=='\n'){
            if(g_wsel>=0){
                int r=wifi_connect(g_wnets[g_wsel].ssid,g_wnets[g_wsel].secured?g_wpw:"");
                if(r==0){g_wconn_ok=1;g_icons[TRAY_WIFI].connected=1;}
                else     g_wconn_fail=1;
                tb_push(); popup_and_bar(); tb_pop();
            }
        } else {
            pop_input_feed(g_wpw,&g_wpwlen,64,c);
            tb_push(); popup_and_bar(); tb_pop();
        }
        return;
    }

    if(g_popup==POP_LAN&&g_lmode==LAN_IP_STATIC){
        if(c=='\t'){g_lffoc=(g_lffoc+1)%5; tb_push();popup_and_bar();tb_pop();}
        else{pop_input_feed(g_lf[g_lffoc],&g_lflen[g_lffoc],16,c); tb_push();popup_and_bar();tb_pop();}
        return;
    }

    if(g_popup==POP_VOL){
        if(c=='+'||c=='k'){if(g_vol<100){g_vol+=5;sound_set_volume(g_vol);tb_push();popup_and_bar();tb_pop();}}
        if(c=='-'||c=='j'){if(g_vol>0)  {g_vol-=5;sound_set_volume(g_vol);tb_push();popup_and_bar();tb_pop();}}
        if(c=='m'||c=='M'){g_muted=!g_muted;sound_set_mute(g_muted);tb_push();popup_and_bar();tb_pop();}
        return;
    }
    if(g_popup==POP_MIC){
        if(c=='+'||c=='k'){if(g_micvol<100){g_micvol+=5;sound_set_mic_volume(g_micvol);tb_push();popup_and_bar();tb_pop();}}
        if(c=='-'||c=='j'){if(g_micvol>0)  {g_micvol-=5;sound_set_mic_volume(g_micvol);tb_push();popup_and_bar();tb_pop();}}
        return;
    }

    if(c==0x1B){internal_close(); taskbar_draw();}
}

void taskbar_open_popup (tray_id_t id){ internal_open(tray_to_pop(id)); }
void taskbar_close_popup(void)        { internal_close(); }
int  taskbar_popup_open (void)        { return g_popup!=POP_NONE; }
void taskbar_refresh_icon(tray_id_t id){ tb_push(); draw_tray_icon((int)id); tb_pop(); }

/*
 * taskbar_set_repaint_cb
 * ──────────────────────
 * Register a callback that the taskbar invokes to restore the screen area
 * previously covered by a popup.
 */
void taskbar_set_repaint_cb(void (*cb)(int x, int y, int w, int h)){
    g_repaint_cb = (tb_repaint_fn)cb;
}

void taskbar_get_kbd_layouts(int active[4], int *nactive, int *dflt){
    for(int i = 0; i < 4; i++) active[i] = g_kb_active[i];
    *nactive = g_kb_nactive;
    *dflt    = g_kb_default;
}

void taskbar_set_kbd_layouts(const int active[4], int nactive, int dflt){
    for(int i = 0; i < 4; i++) g_kb_active[i] = active[i];
    g_kb_nactive = (nactive >= 1 && nactive <= 4) ? nactive : 1;
    g_kb_default = (dflt >= 0 && dflt < g_kb_nactive) ? dflt : 0;
}