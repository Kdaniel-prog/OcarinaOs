/*
 * kernel/desktop/taskbar.c — OcarinaOs System Taskbar  (v2)
 *
 * Changes from v1
 * ───────────────
 *   + taskbar_apply_user_config() — seeds clock + kbd badge from wizard config
 *   + taskbar_set_time()          — lightweight clock-only redraw for RTC tick
 *   + All text via psf_puts / psf_puts_c (crisp PSF2 font, no bitmap hacks)
 *   + Colour palette matches the HTML design reference exactly
 *   + Popup animations: draw immediately from the correct position (no flicker)
 *   + Volume drag handled in on_move callback
 *   + Complete keyboard input routing inside popups
 *
 * Tray layout (right side, left-to-right):
 *   [bell]  |  [mic] [KBD]  |  [lan] [wifi] [bt]  |  [vol]  |  [HH:MM / date]
 */

#include "taskbar.h"
#include "../../hal/psf.h"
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
#include <stdint.h>

/* ═══════════════════════════════════════════════════════════════════════════
 * Colour palette — deep-navy dark design
 * ═══════════════════════════════════════════════════════════════════════════ */
/* Taskbar strip */
#define TB_BG           0x0D1117   /* near-black navy                         */
#define TB_TOP_LINE     0x1A2335   /* 1 px top border                         */
#define TB_BRAND        0x1E2D45   /* "OcarinaOs" label (very dim)             */
#define TB_SEP          0x1A2638   /* vertical separator                       */

/* Icon states */
#define IC_FG           0x64748B   /* default icon fill — slate-500 for visibility */
#define IC_FG_HOV       0x94A3B8   /* hovered                                  */
#define IC_FG_ACT       0x38BDF8   /* open-popup / connected                   */
#define IC_BG_HOV       0x1A2638   /* hover background                         */
#define IC_BG_OPEN      0x0C2030   /* background when popup is open            */
#define IC_DOT_ON       0x10B981   /* green connected dot                      */
#define IC_DOT_OFF      0x1E2D45   /* dim disconnected dot                     */

/* Clock */
#define CK_TIME         0x94A3B8
#define CK_DATE         0x475569

/* Popup panel */
#define POP_SHADOW      0x08111C
#define POP_BG          0xF8FAFC
#define POP_BDR         0xE2E8F0
#define POP_HDR_BG      0xF1F5F9
#define POP_HDR_TXT     0x0F172A
#define POP_HDR_ACCENT  0x0EA5E9   /* left accent bar                         */
#define POP_SEP         0xE2E8F0
#define POP_TXT         0x1E293B
#define POP_TXT_DIM     0x64748B
#define POP_TXT_HINT    0x94A3B8

/* Popup rows */
#define POP_ROW_HOV     0xEFF6FF
#define POP_ROW_SEL     0xE0F2FE
#define POP_ROW_SEL_L   0x0EA5E9   /* left accent on selected row             */

/* Popup buttons */
#define POP_BTN_P       0x0EA5E9
#define POP_BTN_P_H     0x0284C7
#define POP_BTN_P_FG    0xFFFFFF
#define POP_BTN_S_BG    0xF1F5F9
#define POP_BTN_S_BDR   0xE2E8F0
#define POP_BTN_S_FG    0x475569

/* Popup input */
#define POP_INP_BG      0xFFFFFF
#define POP_INP_BDR     0xCBD5E1
#define POP_INP_FOC     0x0EA5E9
#define POP_INP_GLOW    0xBAE6FD

/* Status colours */
#define COL_OK          0x10B981
#define COL_OK_BG       0xD1FAE5
#define COL_OK_DK       0x065F46
#define COL_ERR         0xF43F5E
#define COL_BLUE        0x2563EB
#define COL_BLUE_BG     0xEFF6FF

/* Wi-Fi signal bars */
#define SIG_ON          0x0EA5E9
#define SIG_OFF         0xDDE0E8

/* Volume bar */
#define VOL_FILL        0x0EA5E9
#define VOL_EMPTY       0xDDE0E8
#define VOL_MUTE_FG     0xF43F5E

/* ═══════════════════════════════════════════════════════════════════════════
 * Geometry
 * ═══════════════════════════════════════════════════════════════════════════ */
#define IC_W        40    /* icon cell width  */
#define IC_H        40    /* icon cell height */
#define IC_R         8    /* hover rect corner radius */
#define DOT_R        3    /* status dot radius */
#define SEP_H       22    /* separator height */
#define CLOCK_W     80    /* clock block width */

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

/* PSF wrappers */
static void ts (int x,int y,const char *s,uint32_t fg,uint32_t bg){ psf_puts(x,y,s,fg,bg,1); }
/* Centre-align: compute x manually — avoids psf_puts_c RTL rendering bug */
static void tsc(int cx,int y,const char *s,uint32_t fg,uint32_t bg){
    int x = cx - psf_str_w(s,1)/2;
    psf_puts(x,y,s,fg,bg,1);
}
static int  tsw(const char *s){ return psf_str_w(s,1); }
static int  tgh(void){ return psf_glyph_h(1); }

/* ═══════════════════════════════════════════════════════════════════════════
 * Pixel-art tray icons  (18×18 bounding box centred at cx,cy)
 * ═══════════════════════════════════════════════════════════════════════════ */
static void ip(int x,int y,int w,int h,uint32_t c){ gfx_fill_rect(x,y,w,h,c); }
static void ie(int x,int y,int rx,int ry,uint32_t c){ gfx_fill_ellipse(x,y,rx,ry,c); }

/* Bell */
static void icon_bell(int cx,int cy,uint32_t c){
    int x=cx-9,y=cy-9;
    ip(x+5,y+1,8,1,c);ip(x+3,y+2,12,1,c);ip(x+2,y+3,14,1,c);ip(x+1,y+4,16,1,c);
    ip(x+1,y+5,2,6,c);ip(x+15,y+5,2,6,c);
    ip(x+1,y+11,16,2,c);
    ip(x+7,y+13,4,1,c);
    ie(cx,cy+6,3,3,c);
}

/* Microphone */
static void icon_mic(int cx,int cy,uint32_t c){
    int x=cx-9,y=cy-9;
    gfx_fill_rect_rounded(x+4,y,10,12,4,c);
    ip(x+7,y+12,4,3,c);
    ip(x+1,y+12,16,2,c);ip(x+2,y+14,14,1,c);ip(x+3,y+15,12,1,c);
    ip(x+5,y+16,8,2,c);
}

/* LAN / antenna arcs */
static void icon_lan(int cx,int cy,uint32_t c){
    int bx=cx,by=cy+4;
    for(int dx=-7;dx<=7;dx++){int dy2=49-dx*dx,dy=0;while((dy+1)*(dy+1)<=dy2)dy++;if(dy>0)ip(bx+dx,by-dy,1,2,c);}
    for(int dx=-4;dx<=4;dx++){int dy2=16-dx*dx,dy=0;while((dy+1)*(dy+1)<=dy2)dy++;if(dy>0)ip(bx+dx,by-dy,1,2,c);}
    for(int dx=-2;dx<=2;dx++){int dy2=4 -dx*dx,dy=0;while((dy+1)*(dy+1)<=dy2)dy++;if(dy>0)ip(bx+dx,by-dy,1,2,c);}
    ie(bx,by,3,3,c);
}

/* Wi-Fi (strength 0-4) */
static void icon_wifi(int cx,int cy,int strength,uint32_t con,uint32_t coff){
    int bx=cx,by=cy+5;
    static const int r[4]={3,6,9,12};
    for(int i=0;i<4;i++){
        uint32_t col=(i<strength)?con:coff;
        int ri=r[i];
        for(int dx=-ri;dx<=ri;dx++){
            int dy2=ri*ri-dx*dx,dy=0;
            while((dy+1)*(dy+1)<=dy2)dy++;
            if(dy>0&&by-dy>=cy-9) ip(bx+dx,by-dy,1,2,col);
        }
    }
    ie(bx,by,3,3,con);
}

/* Bluetooth rune */
static void icon_bt(int cx,int cy,uint32_t c){
    int x=cx-4,y=cy-8;
    ip(x+4,y,2,16,c);
    ip(x+4,y,8,1,c);ip(x+5,y+1,7,1,c);ip(x+6,y+2,6,1,c);ip(x+7,y+3,5,1,c);
    ip(x+4,y+7,8,1,c);ip(x+4,y+8,8,1,c);
    ip(x+5,y+9,7,1,c);ip(x+6,y+10,6,1,c);ip(x+7,y+11,5,1,c);
    ip(x+4,y+15,8,1,c);ip(x+5,y+14,7,1,c);
    ip(x+4,y+4,6,1,c);ip(x+3,y+3,1,1,c);
    ip(x+4,y+12,6,1,c);ip(x+3,y+13,1,1,c);
}

/* Volume speaker */
static void icon_vol(int cx,int cy,int level,uint32_t c){
    int x=cx-9,y=cy-8;
    ip(x+1,y+5,4,6,c);
    for(int i=0;i<5;i++){ip(x+4+i,y+4-i,1,1,c);ip(x+4+i,y+11+i,1,1,c);}
    ip(x+5,y+5,2,6,c);
    if(level==0){
        ip(x+11,y+4,2,2,c);ip(x+14,y+4,2,2,c);
        ip(x+12,y+6,2,2,c);ip(x+13,y+8,2,2,c);
        ip(x+11,y+10,2,2,c);ip(x+14,y+10,2,2,c);
    }
    if(level>=1){ip(x+10,y+5,1,6,c);ip(x+11,y+4,1,8,c);}
    if(level>=2){ip(x+13,y+3,1,10,c);ip(x+14,y+2,1,12,c);}
    if(level>=3){ip(x+16,y+1,1,14,c);ip(x+17,y,1,16,c);}
}

/* Lock icon (used in Wi-Fi popup) */
static void draw_lock(int x,int y,uint32_t c){
    ip(x+2,y,6,1,c);ip(x+1,y+1,8,1,c);
    ip(x,y+2,2,4,c);ip(x+8,y+2,2,4,c);
    ip(x,y+6,10,7,c);
    ie(x+5,y+9,2,2,0xFFFFFF);ip(x+4,y+10,3,3,0xFFFFFF);
}

/* Signal strength bars (Wi-Fi popup) */
static void draw_sig_bars(int ox,int oy,int strength){
    static const int bh[4]={4,7,11,15};
    for(int i=0;i<4;i++){
        uint32_t c=(i<strength)?SIG_ON:SIG_OFF;
        ip(ox+i*5,oy+(15-bh[i]),3,bh[i],c);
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
    case TRAY_NOTIF: icon_bell(cx,cy,fg); break;
    case TRAY_MIC:   icon_mic(cx,cy,fg);  break;
    case TRAY_KBD: {
        const char *lid = kbd_active_layout ? kbd_active_layout->id : "us";
        char buf[4];
        buf[0] = lid[0] & ~0x20;
        buf[1] = lid[1] ? (lid[1] & ~0x20) : 0;
        buf[2] = 0;
        int tw = tsw(buf);
        ts(cx-tw/2, cy-tgh()/2, buf, fg, bg);
        return; /* no dot for kbd */
    }
    case TRAY_LAN:  icon_lan(cx,cy,fg); break;
    case TRAY_WIFI: {
        int s = (wifi_status()==WIFI_CONNECTED)?4:0;
        icon_wifi(cx,cy,s,fg,IC_DOT_OFF);
        break;
    }
    case TRAY_BT:   icon_bt(cx,cy,fg); break;
    case TRAY_VOL: {
        int lv = g_muted?0 : g_vol>60?3 : g_vol>20?2 : g_vol>0?1 : 0;
        icon_vol(cx,cy,lv,fg);
        break;
    }
    default: break;
    }

    /* Status dot */
    int dx = r->x + r->w - 9;
    int dy = r->y + r->h - 9;
    uint32_t dot = g_icons[id].connected ? IC_DOT_ON : IC_DOT_OFF;
    ie(dx,dy,DOT_R,DOT_R,dot);
    gfx_draw_ellipse(dx,dy,DOT_R+1,DOT_R+1,TB_BG);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Taskbar base strip + clock
 * ═══════════════════════════════════════════════════════════════════════════ */
static void draw_taskbar_base(void){
    gfx_fill_rect(0, TB_Y, g_sw, TASKBAR_H, TB_BG);
    gfx_fill_rect(0, TB_Y, g_sw, 1, TB_TOP_LINE);
    ts(14, TB_Y+(TASKBAR_H-tgh())/2, "OcarinaOs", TB_BRAND, TB_BG);

    int shy = TB_Y + (TASKBAR_H-SEP_H)/2;
    /* before bell */
    gfx_fill_rect(g_icons[TRAY_NOTIF].rect.x - 7, shy, 1, SEP_H, TB_SEP);
    /* between kbd and lan */
    int smid = (g_icons[TRAY_KBD].rect.x + IC_W + g_icons[TRAY_LAN].rect.x)/2;
    gfx_fill_rect(smid, shy, 1, SEP_H, TB_SEP);
    /* between bt and vol */
    gfx_fill_rect(g_icons[TRAY_VOL].rect.x - 5, shy, 1, SEP_H, TB_SEP);
    /* before clock */
    gfx_fill_rect(g_sw - CLOCK_W - 5, shy, 1, SEP_H, TB_SEP);
}

static void draw_clock(void){
    int cx = g_sw - CLOCK_W/2;

    /* Erase */
    gfx_fill_rect(g_sw - CLOCK_W, TB_Y, CLOCK_W, TASKBAR_H, TB_BG);

    /* Time  HH:MM  (scale 2) — manual centre to avoid psf_puts_c RTL bug */
    char tbuf[6];
    tb_itoa2(g_ch,tbuf); tbuf[2]=':'; tb_itoa2(g_cm,tbuf+3); tbuf[5]=0;
    {
        int tx = cx - psf_str_w(tbuf,2)/2;
        psf_puts(tx, TB_Y + 4, tbuf, CK_TIME, TB_BG, 2);
    }

    /* Date  DD.MM.YYYY  (scale 1) */
    char dbuf[12];
    char dy[4], dm[4], dY[8];
    tb_itoa2(g_cd,dy); tb_itoa2(g_cmo,dm); tb_itoa(g_cy,dY);
    int i=0;
    for(int k=0;dy[k];k++){ dbuf[i++]=dy[k]; } dbuf[i++]='.';
    for(int k=0;dm[k];k++){ dbuf[i++]=dm[k]; } dbuf[i++]='.';
    for(int k=0;dY[k];k++){ dbuf[i++]=dY[k]; } dbuf[i]=0;
    int dw = tsw(dbuf);
    ts(cx-dw/2, TB_Y+TASKBAR_H-tgh()-5, dbuf, CK_DATE, TB_BG);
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
    /* Shadow */
    gfx_fill_rect_rounded(x+3,y+3,w,h,POP_R,POP_SHADOW);
    /* Panel */
    gfx_fill_rect_rounded(x,y,w,h,POP_R,POP_BG);
    gfx_draw_rect_rounded(x,y,w,h,POP_R,POP_BDR);
    /* Header band */
    gfx_fill_rect(x+1,y+1,w-2,POP_HDR_H-1,POP_HDR_BG);
    /* Accent left bar */
    gfx_fill_rect(x,y,3,POP_HDR_H,POP_HDR_ACCENT);
    /* Title */
    ts(x+14, y+(POP_HDR_H-tgh())/2, title, POP_HDR_TXT, POP_HDR_BG);
    /* Header bottom divider */
    gfx_fill_rect(x,y+POP_HDR_H,w,1,POP_SEP);
    /* Close button */
    int cbx=x+w-POP_CLOSE-8, cby=y+(POP_HDR_H-POP_CLOSE)/2;
    gfx_fill_rect_rounded(cbx,cby,POP_CLOSE,POP_CLOSE,6,POP_BTN_S_BG);
    gfx_draw_rect_rounded(cbx,cby,POP_CLOSE,POP_CLOSE,6,POP_BDR);
    tsc(cbx+POP_CLOSE/2, cby+(POP_CLOSE-tgh())/2, "x", POP_TXT_DIM, POP_BTN_S_BG);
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

static void pbadge(int x,int y,const char *txt,uint32_t bg,uint32_t fg){
    int bw=tsw(txt)+10, bh=tgh()+6;
    gfx_fill_rect_rounded(x,y,bw,bh,4,bg);
    ts(x+5,y+3,txt,fg,bg);
}

static void prow_bg(int y,int h,int sel){
    int x=g_prect.x+1, w=g_prect.w-2;
    gfx_fill_rect(x,y,w,h, sel?POP_ROW_SEL:POP_BG);
    if(sel) ip(x,y+(h-22)/2,3,22,POP_ROW_SEL_L);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * POPUP: Notifications
 * ═══════════════════════════════════════════════════════════════════════════ */
static void draw_popup_notif(void){
    popup_open_rect(TRAY_NOTIF, POP_W, POP_HDR_H+80);
    popup_shell("Notifications");
    int cy=g_prect.y+POP_HDR_H+22;
    tsc(g_prect.x+POP_W/2, cy, "No new notifications.", POP_TXT_HINT, POP_BG);
    ts(g_prect.x+POP_PAD, cy+tgh()+8, "OcarinaOs started successfully.", POP_TXT_DIM, POP_BG);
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
    int px=g_prect.x, ry=g_prect.y+POP_HDR_H+8;

    if(g_wcnt==0){
        ts(px+POP_PAD,ry+10,"No networks found.",POP_TXT_HINT,POP_BG);
        goto draw_buttons;
    }

    for(int i=0;i<g_wcnt;i++){
        int sel=(i==g_wsel);
        prow_bg(ry,WR_H,sel);
        draw_sig_bars(px+POP_PAD, ry+(WR_H-15)/2, g_wnets[i].signal);
        int nx=px+POP_PAD+26;
        ts(nx, ry+(WR_H-tgh())/2, g_wnets[i].ssid, sel?POP_ROW_SEL_L:POP_TXT, sel?POP_ROW_SEL:POP_BG);
        if(g_wconn_ok&&sel&&wifi_status()==WIFI_CONNECTED)
            pbadge(px+POP_W-70, ry+(WR_H-tgh()-6)/2,"connected",COL_OK_BG,COL_OK_DK);
        if(g_wnets[i].secured)
            draw_lock(px+POP_W-22, ry+(WR_H-13)/2, sel?POP_ROW_SEL_L:POP_TXT_HINT);
        else
            pbadge(px+POP_W-48, ry+(WR_H-tgh()-6)/2,"open",POP_HDR_BG,POP_TXT_DIM);
        gfx_fill_rect(px+2,ry+WR_H-1,POP_W-4,1,POP_SEP);
        ry+=WR_H;
    }

    if(g_wsel>=0&&g_wnets[g_wsel].secured){
        ry+=8;
        char lbl[80]; tb_scopy(lbl,"Password — ",11);
        int ll=tb_slen(lbl); tb_scopy(lbl+ll,g_wnets[g_wsel].ssid,64);
        ts(px+POP_PAD,ry,lbl,POP_TXT_DIM,POP_BG); ry+=tgh()+4;
        pinput(px+POP_PAD,ry,POP_W-POP_PAD*2,WPW_H,g_wpw,"Wi-Fi password",g_wpw_foc,1);
        ry+=WPW_H+10;
    } else ry+=10;

    if(g_wconn_fail) ts(px+POP_PAD,ry-4,"Connection failed.",COL_ERR,POP_BG);
    else if(g_wconn_ok) ts(px+POP_PAD,ry-4,"Connected!",COL_OK,POP_BG);

draw_buttons:;
    int skip_w=tsw("Skip")+20, conn_w=tsw("Connect")+24;
    int bx=px+POP_W-POP_PAD-conn_w;
    int br=g_prect.y+wpop_h()-WBT_H-10;
    pbtn(bx,br,conn_w,WBT_H,g_wconn_ok?"Continue":"Connect",1,0);
    pbtn(bx-skip_w-8,br,skip_w,WBT_H,"Skip",0,0);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * POPUP: Bluetooth
 * ═══════════════════════════════════════════════════════════════════════════ */
#define BR_H  46
#define BP_W  72
#define BP_H  28

static void draw_popup_bt(void){
    int ph=POP_HDR_H+8+g_bcnt*BR_H+12; if(ph<POP_HDR_H+80)ph=POP_HDR_H+80;
    popup_open_rect(TRAY_BT, POP_W, ph);
    popup_shell("Bluetooth Devices");
    int px=g_prect.x, ry=g_prect.y+POP_HDR_H+8;

    if(g_bcnt==0){
        ts(px+POP_PAD,ry+10,"No devices found.",POP_TXT_HINT,POP_BG); return;
    }

    for(int i=0;i<g_bcnt;i++){
        int paired=g_bdevs[i].paired;
        icon_bt(px+POP_PAD+10, ry+BR_H/2, paired?COL_BLUE:POP_TXT_HINT);
        ts(px+POP_PAD+24, ry+(BR_H-tgh()*2-4)/2, g_bdevs[i].name, POP_TXT, POP_BG);
        ts(px+POP_PAD+24, ry+(BR_H-tgh()*2-4)/2+tgh()+3, g_bdevs[i].type, POP_TXT_DIM, POP_BG);
        int bx2=px+POP_W-BP_W-POP_PAD, by=ry+(BR_H-BP_H)/2;
        if(paired){
            gfx_fill_rect_rounded(bx2,by,BP_W,BP_H,7,COL_OK_BG);
            gfx_draw_rect_rounded(bx2,by,BP_W,BP_H,7,COL_OK);
            tsc(bx2+BP_W/2,by+(BP_H-tgh())/2,"Paired",COL_OK_DK,COL_OK_BG);
        } else {
            pbtn(bx2,by,BP_W,BP_H,"Pair",0,0);
        }
        gfx_fill_rect(px+2,ry+BR_H-1,POP_W-4,1,POP_SEP);
        ry+=BR_H;
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * POPUP: LAN
 * ═══════════════════════════════════════════════════════════════════════════ */
#define LC_H  52
#define LT_H  34
#define LF_H  30

static const char *lan_flbl[5]={"IP","Mask","Gateway","DNS 1","DNS 2"};
static const char *lan_fph [5]={"192.168.1.100","255.255.255.0","192.168.1.1","8.8.8.8","8.8.4.4"};

static int lan_ph(void){
    int h=POP_HDR_H+8+LC_H+8+LT_H+8;
    h+=(g_lmode==LAN_IP_STATIC)?(5*(LF_H+18)+8):32;
    h+=LT_H+12; return h;
}

static void draw_popup_lan(void){
    popup_open_rect(TRAY_LAN,POP_W,lan_ph());
    popup_shell("Wired LAN");
    int px=g_prect.x, ry=g_prect.y+POP_HDR_H+8;

    /* Adapter card */
    gfx_fill_rect_rounded(px+POP_PAD,ry,POP_W-POP_PAD*2,LC_H,8,POP_HDR_BG);
    gfx_draw_rect_rounded(px+POP_PAD,ry,POP_W-POP_PAD*2,LC_H,8,POP_BDR);
    if(g_lhas){
        uint32_t dc=g_ladapter.link_up?COL_OK:POP_TXT_HINT;
        ie(px+POP_PAD+14,ry+LC_H/2,6,6,dc);
        ts(px+POP_PAD+26,ry+10,g_ladapter.iface,POP_TXT,POP_HDR_BG);
        ts(px+POP_PAD+26,ry+24,g_ladapter.mac,POP_TXT_DIM,POP_HDR_BG);
        if(g_ladapter.link_up){
            char spd[16]; tb_itoa(g_ladapter.speed_mbps,spd);
            char sl[20]; tb_scopy(sl,spd,16);
            int n=tb_slen(sl); sl[n]='M';sl[n+1]='b';sl[n+2]='p';sl[n+3]='s';sl[n+4]=0;
            pbadge(px+POP_W-POP_PAD-tsw(sl)-12,ry+(LC_H-tgh()-6)/2,sl,COL_OK_BG,COL_OK_DK);
        }
    } else {
        ts(px+POP_PAD+12,ry+(LC_H-tgh())/2,"No adapter found.",POP_TXT_HINT,POP_HDR_BG);
    }
    ry+=LC_H+8;

    /* Mode toggle */
    int hw=(POP_W-POP_PAD*2-8)/2;
    const char *modes[2]={"DHCP (auto)","Static IP"};
    for(int i=0;i<2;i++){
        int sel=((int)g_lmode==i);
        int bx2=px+POP_PAD+i*(hw+8);
        uint32_t bg=sel?POP_ROW_SEL:POP_HDR_BG;
        uint32_t bdr=sel?POP_ROW_SEL_L:POP_BDR;
        uint32_t fg2=sel?POP_ROW_SEL_L:POP_TXT_DIM;
        gfx_fill_rect_rounded(bx2,ry,hw,LT_H,7,bg);
        gfx_draw_rect_rounded(bx2,ry,hw,LT_H,7,bdr);
        if(sel) ip(bx2,ry+(LT_H-18)/2,3,18,POP_ROW_SEL_L);
        tsc(bx2+hw/2,ry+(LT_H-tgh())/2,modes[i],fg2,bg);
    }
    ry+=LT_H+8;

    if(g_lmode==LAN_IP_DHCP){
        gfx_fill_rect_rounded(px+POP_PAD,ry,POP_W-POP_PAD*2,28,6,COL_OK_BG);
        ts(px+POP_PAD+8,ry+(28-tgh())/2,"DHCP — IP assigned automatically.",COL_OK_DK,COL_OK_BG);
        ry+=36;
    } else {
        for(int i=0;i<5;i++){
            int foc=(g_lffoc==i);
            ts(px+POP_PAD,ry,lan_flbl[i],POP_TXT_DIM,POP_BG); ry+=tgh()+2;
            pinput(px+POP_PAD,ry,POP_W-POP_PAD*2,LF_H,g_lf[i],lan_fph[i],foc,0);
            ry+=LF_H+10;
        }
    }

    /* Apply button */
    if(g_lcfg){
        char ip_str[16]=""; lan_get_ip(ip_str,16);
        char msg[40]; tb_scopy(msg,"Applied: ",9);
        int ml=tb_slen(msg); tb_scopy(msg+ml,ip_str,16);
        ts(px+POP_PAD,ry,msg,COL_OK,POP_BG);
    }
    int bw=tsw(g_lcfg?"Continue":"Apply")+24;
    pbtn(px+POP_W-POP_PAD-bw,ry+4,bw,LT_H,g_lcfg?"Continue":"Apply",1,0);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * POPUP: Sound
 * ═══════════════════════════════════════════════════════════════════════════ */
#define SR_H  38
#define SV_H  20

static void draw_vol_bar(int x,int y,int w,int vol,int muted){
    uint32_t fill=muted?VOL_MUTE_FG:VOL_FILL;
    int bh=6,by=y+(SV_H-bh)/2;
    gfx_fill_rect_rounded(x,by,w,bh,3,VOL_EMPTY);
    int fw=vol*w/100; if(fw>0) gfx_fill_rect_rounded(x,by,fw,bh,3,fill);
    int tx=x+fw; if(tx<x)tx=x; if(tx>x+w-2)tx=x+w-2;
    ie(tx,y+SV_H/2,8,8,muted?VOL_MUTE_FG:POP_ROW_SEL_L);
    gfx_draw_ellipse(tx,y+SV_H/2,9,9,POP_INP_GLOW);
    ie(tx,y+SV_H/2,3,3,POP_BG);
    char vb[8]; tb_itoa(vol,vb);
    ts(tx+12,y+(SV_H-tgh())/2,vb,POP_TXT,POP_BG);
}

static int snd_ph(void){
    return POP_HDR_H+8+tgh()+6+g_ocnt*SR_H+12+SV_H+14+1+10+SV_H+14;
}

static void draw_popup_sound(void){
    popup_open_rect(TRAY_VOL,SND_POP_W,snd_ph());
    popup_shell("Sound");
    int px=g_prect.x, pw=g_prect.w, ry=g_prect.y+POP_HDR_H+8;

    ts(px+POP_PAD,ry,"Output",POP_TXT_HINT,POP_BG); ry+=tgh()+6;

    for(int i=0;i<g_ocnt;i++){
        int sel=(i==g_osel);
        prow_bg(ry,SR_H,sel);
        int lv=g_muted?0:g_vol>60?3:g_vol>20?2:1;
        icon_vol(px+POP_PAD+10,ry+SR_H/2,sel?lv:1,sel?POP_ROW_SEL_L:POP_TXT_HINT);
        ts(px+POP_PAD+24,ry+(SR_H-tgh())/2,
           g_outs[i].name, sel?POP_ROW_SEL_L:POP_TXT, sel?POP_ROW_SEL:POP_BG);
        if(sel) pbadge(px+pw-POP_PAD-tsw("Active")-10,
                       ry+(SR_H-tgh()-6)/2,"Active",POP_ROW_SEL_L,POP_BTN_P_FG);
        gfx_fill_rect(px+2,ry+SR_H-1,pw-4,1,POP_SEP);
        ry+=SR_H;
    }

    psep(ry); ry+=12;

    ts(px+POP_PAD,ry,"Volume",POP_TXT_HINT,POP_BG); ry+=tgh()+4;
    int mb_w=tsw(g_muted?"Muted":"On")+18;
    uint32_t mbg=g_muted?VOL_MUTE_FG:POP_BTN_S_BG;
    uint32_t mfg=g_muted?POP_BTN_P_FG:POP_BTN_S_FG;
    gfx_fill_rect_rounded(px+POP_PAD,ry,mb_w,SV_H,5,mbg);
    tsc(px+POP_PAD+mb_w/2,ry+(SV_H-tgh())/2,g_muted?"Muted":"On",mfg,mbg);
    int slx=px+POP_PAD+mb_w+8, slw=pw-POP_PAD*2-mb_w-8-36;
    draw_vol_bar(slx,ry,slw,g_vol,g_muted);
    ry+=SV_H+14;

    psep(ry); ry+=10;

    ts(px+POP_PAD,ry,"Microphone",POP_TXT_HINT,POP_BG); ry+=tgh()+4;
    draw_vol_bar(px+POP_PAD,ry,pw-POP_PAD*2-36,g_micvol,0);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * POPUP: Keyboard layout
 * ═══════════════════════════════════════════════════════════════════════════ */
static const struct{ const char *id, *name; } kl[4]={
    {"us","US QWERTY"},{"hu","HU QWERTZ"},{"de","DE QWERTZ"},{"fr","FR AZERTY"},
};

static void draw_popup_kbd(void){
    int ph=POP_HDR_H+4*(POP_ROW_H-4)+12;
    popup_open_rect(TRAY_KBD,KBD_POP_W,ph);
    popup_shell("Keyboard Layout");
    int px=g_prect.x, ry=g_prect.y+POP_HDR_H+4;

    for(int i=0;i<4;i++){
        int sel=kbd_active_layout&&tb_streq(kbd_active_layout->id,kl[i].id);
        int rh=POP_ROW_H-4;
        prow_bg(ry,rh,sel);
        char code[4]; code[0]=kl[i].id[0]&~0x20;
        code[1]=kl[i].id[1]?(kl[i].id[1]&~0x20):0; code[2]=0;
        int bw=tsw(code)+10, bh=tgh()+6;
        uint32_t bbg=sel?POP_ROW_SEL_L:POP_HDR_BG, bfg=sel?POP_BTN_P_FG:POP_TXT_DIM;
        gfx_fill_rect_rounded(px+POP_PAD,ry+(rh-bh)/2,bw,bh,4,bbg);
        tsc(px+POP_PAD+bw/2,ry+(rh-tgh())/2,code,bfg,bbg);
        ts(px+POP_PAD+bw+8,ry+(rh-tgh())/2,kl[i].name,
           sel?POP_ROW_SEL_L:POP_TXT, sel?POP_ROW_SEL:POP_BG);
        if(sel) ts(px+KBD_POP_W-20,ry+(rh-tgh())/2,"v",POP_ROW_SEL_L,POP_ROW_SEL);
        gfx_fill_rect(px+2,ry+rh,KBD_POP_W-4,1,POP_SEP);
        ry+=rh+1;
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
    if(g_popup!=POP_NONE)
        gfx_fill_rect(g_prect.x-4,g_prect.y-4,g_prect.w+8,g_prect.h+12,0);
    g_popup=p;
    if(p==POP_WIFI)  fetch_wifi();
    if(p==POP_BT)    fetch_bt();
    if(p==POP_LAN)   fetch_lan();
    if(p==POP_SOUND) fetch_sound();
    draw_active_popup();
}

static void internal_close(void){
    if(g_popup==POP_NONE) return;
    /* Erase popup region by redrawing the desktop underneath it.
     * Caller must follow up with taskbar_draw() if needed.       */
    gfx_fill_rect(g_prect.x-4,g_prect.y-4,g_prect.w+8,g_prect.h+12,0);
    g_popup=POP_NONE;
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

    if(psf_init() != 0)
        serial_puts("[Taskbar] WARNING: PSF font init failed\n");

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

    serial_puts("[Taskbar] Initialized (v2, PSF2 font)\n");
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