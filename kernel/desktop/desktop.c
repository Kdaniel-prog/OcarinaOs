/*
 * desktop.c — OcarinaOs Desktop Environment (refactored)
 *
 * Architecture:
 *   - Persistent z=0 BLEND_OPAQUE surface for wallpaper + desktop icons
 *   - Taskbar strip: logo | running-app buttons | search bar | [system tray]
 *   - Apps live in kernel/apps/{terminal,brave,disk}/
 *   - Each launched app is tracked; on_close_notify removes it from the bar
 */

#include "desktop.h"
#include "../apps/apps.h"
#include "../apps/terminal/terminal.h"
#include "display/fb.h"
#include "display/gfx.h"
#include "display/font_atlas.h"
#include "platform/serial.h"
#include "input/mouse.h"
#include "input/kbd.h"
#include "../../kernel/wm/wm.h"
#include "../../kernel/shell/kshell.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/gui/event.h"
#include "../../kernel/gui/compositor.h"
#include "../../kernel/gui/surface.h"
#include "../../kernel/gui/taskbar.h"
#include "../../kernel/net/tcpip.h"
#include "../../kernel/vfs/vfs.h"
#include "../../kernel/vfs/ramfs.h"
#include "../../kernel/setup/setup_wizard.h"
#include <stdint.h>
#include "ui_scale.h"

/* ── Tick counter (100 Hz PIT, defined in main.c) ───────────────────────── */
extern volatile uint64_t tick_count;

/* ── Screen size ─────────────────────────────────────────────────────────── */
static int g_sw = 0;
static int g_sh = 0;

/* ── Desktop surface (z=0, wallpaper base layer) ─────────────────────────── */
static surface_t *g_desk_surf = NULL;

static inline void desk_push(void){
    if(g_desk_surf)
        gfx_push_target(g_desk_surf->pixels,
                        g_desk_surf->x, g_desk_surf->y,
                        g_desk_surf->w, g_desk_surf->h);
}
static inline void desk_pop(void){
    if(g_desk_surf){ gfx_pop_target(); surface_mark_dirty(g_desk_surf); }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Wallpaper — purple mountain night scene
 * ═══════════════════════════════════════════════════════════════════════════ */
static uint32_t wp_lerp(uint32_t a, uint32_t b, int t, int mx){
    if(mx<=0) return b; if(t<=0) return a; if(t>=mx) return b;
    int ra=(a>>16)&0xFF, ga=(a>>8)&0xFF, ba=a&0xFF;
    int rb=(b>>16)&0xFF, gb=(b>>8)&0xFF, bb=b&0xFF;
    return (uint32_t)(((ra+(rb-ra)*t/mx)<<16)|((ga+(gb-ga)*t/mx)<<8)|(uint32_t)(ba+(bb-ba)*t/mx));
}
static void wp_tri(int px, int py, int bx0, int bx1, int by, uint32_t col){
    if(by<py){int t=py;py=by;by=t;} int dy=by-py; if(dy==0)dy=1;
    for(int y=py;y<=by;y++){
        int prog=y-py, lx=px+(bx0-px)*prog/dy, rx=px+(bx1-px)*prog/dy;
        if(rx<lx){int t=lx;lx=rx;rx=t;} if(lx<0)lx=0; if(rx>g_sw)rx=g_sw;
        if(rx>lx) gfx_fill_rect(lx,y,rx-lx,1,col);
    }
}
static void wp_pine(int tx,int ty,int hbw,int by,uint32_t col){
    wp_tri(tx,ty,tx-hbw,tx+hbw,by,col);
}

static void draw_wallpaper(void){
    int W=g_sw, DH=g_sh-TASKBAR_H;
    gfx_fill_gradient_v(0,0,W,DH*14/100,0x0A0125,0x0E0230);
    gfx_fill_gradient_v(0,DH*14/100,W,DH*22/100,0x0E0230,0x1C0845);
    gfx_fill_gradient_v(0,DH*36/100,W,DH*14/100,0x1C0845,0x3A1158);
    gfx_fill_gradient_v(0,DH*50/100,W,DH*12/100,0x3A1158,0x6A2068);
    gfx_fill_gradient_v(0,DH*62/100,W,DH*6/100,0x6A2068,0x8C3070);
    for(int i=0;i<90;i++){
        uint32_t rng=(uint32_t)i*2654435761u^0xDEAD1234u;
        int sx=(int)((rng>>13)%(uint32_t)W), sy=(int)((rng&0x1FFF)%(uint32_t)(DH*58/100));
        int br=140+(int)((rng>>21)&0x73); uint32_t sc=(uint32_t)((br<<16)|(br<<8)|br);
        if((rng>>28)<3) gfx_fill_rect(sx,sy,2,2,sc); else gfx_fill_rect(sx,sy,1,1,sc);
    }
    {int mx2=W*74/100,my2=DH*18/100; gfx_fill_ellipse(mx2,my2,26,26,0xF2EAD8); gfx_fill_ellipse(mx2+16,my2-6,24,24,0x150540);}
    int mbase=DH*67/100;
    wp_tri(W*(-2)/100,DH*44/100,W*(-14)/100,W*26/100,mbase,0x211540);
    wp_tri(W*18/100,DH*36/100,W*(-4)/100,W*40/100,mbase,0x261848);
    wp_tri(W*60/100,DH*40/100,W*44/100,W*78/100,mbase,0x221540);
    wp_tri(W*80/100,DH*38/100,W*62/100,W*98/100,mbase,0x261848);
    wp_tri(W*100/100,DH*46/100,W*85/100,W*110/100,mbase,0x1E1238);
    {int pk_x=W*50/100,pk_y=DH*28/100,mb2=DH*72/100;
     wp_tri(pk_x,pk_y,W*18/100,W*82/100,mb2,0x382858);
     wp_tri(pk_x,pk_y,pk_x,W*78/100,mb2,0x402E62);
     int sn_y=DH*42/100;
     wp_tri(pk_x,pk_y,pk_x-W*9/100,pk_x+W*8/100,sn_y,0xC8A0B4);
     wp_tri(pk_x,pk_y,pk_x-W*4/100,pk_x+W*4/100,pk_y+DH*7/100,0xE2C4D0);
     wp_tri(pk_x,pk_y,pk_x,pk_x+W*6/100,sn_y,0xB8909E);}
    {int fog_y0=DH*58/100,fog_y1=DH*72/100;
     for(int y=fog_y0;y<fog_y1;y++){
         int t=(y-fog_y0)*100/(fog_y1-fog_y0), op=(t<50)?(t*2):(200-t*2);
         uint32_t mist=0xB0A4CC, base_col;
         if(y<DH*63/100) base_col=wp_lerp(0x6A2068,0x8C3070,(y-DH*50/100)*100/(DH*13/100),100);
         else base_col=0x382858;
         gfx_fill_rect(0,y,W,1,wp_lerp(base_col,mist,op,100));
     }}
    {uint32_t tcol=0x1C1838; int tb=DH*76/100;
     for(int i=0;i<32;i++){
         uint32_t rng=(uint32_t)i*1234567891u^0xBEEFCAFEu;
         int tx=(int)((rng>>10)%(uint32_t)W), th=DH*9/100+(int)((rng&0xFF)*DH*5/100/255);
         wp_pine(tx,tb-th,th*36/100,tb,tcol);
     }}
    {uint32_t tcol=0x171530; int tb=DH*87/100;
     for(int i=0;i<10;i++){
         uint32_t rng=(uint32_t)i*987654321u^0xCAFEBABEu;
         int tx=i*(W*8/100)/10+(int)((rng>>16)%(uint32_t)(W*5/100));
         int th=DH*18/100+(int)((rng&0xFF)*DH*10/100/255);
         wp_pine(tx,tb-th,th*33/100,tb,tcol);
     }
     for(int i=0;i<7;i++){
         int tx=W*78/100+i*(W*4/100), th=DH*28/100+i*(DH*4/100)/7;
         wp_pine(tx,tb-th,th*30/100,tb,0x131228);
     }}
    gfx_fill_gradient_v(0,DH*82/100,W,DH*18/100+TASKBAR_H,0x212448,0x16183C);
    {int gx=W*38/100,gw=W*24/100,gy=DH*52/100,gh=DH*14/100;
     for(int y=gy;y<gy+gh;y++){
         int t=(y-gy)*100/gh, op=(t<50)?(t*2):(200-t*2);
         gfx_fill_rect(gx,y,gw,1,wp_lerp(0xC05070,0x8C3070,op,100));
     }}
}

static void draw_watermark(void){
    const char *txt="OcarinaOs";
    int tw=font_atlas_str_w(txt,11);
    int wx=g_sw-tw-14, wy=g_sh-TASKBAR_H-font_atlas_glyph_h(11)-10;
    font_atlas_draw_str(wx,wy,txt,0x3A3060,0xFF000000,11);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Desktop icons
 * ═══════════════════════════════════════════════════════════════════════════ */
/* 720p baseline icon sizes — scale at runtime via ui_dp() */
#define DICON_W_B      72
#define DICON_H_B      72
#define DICON_LABEL_H_B 18
#define DICON_GAP_B    16
#define DICON_COL_X_B  40
#define DICON_ROW1_Y_B 40
#define DICON_COUNT     2   /* Terminal + Brave only on desktop */

/* Runtime-scaled values (set in desktop_start) */
static int DICON_W, DICON_H, DICON_LABEL_H;

/* Forward declaration */
/* mode: 0=normal  1=hover  2=selected */
static void draw_dicon(int i, int mode);

typedef struct{ int app_idx; int x, y; } desk_icon_pos_t;
static desk_icon_pos_t g_dicons[DICON_COUNT];

static void draw_term_icon(int ix, int iy, int mode){
    int dw=DICON_W, dh=DICON_H;
    for(int k=0;k<4;k++){
        uint32_t gc=wp_lerp(0x5500CC,0x0099EE,k*33,100);
        gfx_draw_rect_rounded(ix-k,iy-k,dw+k*2,dh+k*2,ui_dp(16)+k,gc);
    }
    uint32_t bg=(mode==1)?0xF2F6FF:(mode==2)?0xE0F0FF:0xFFFFFF;
    gfx_fill_rect_rounded(ix+ui_dp(4),iy+ui_dp(4),dw-ui_dp(8),dh-ui_dp(8),ui_dp(12),bg);
    gfx_fill_rect(ix+ui_dp(12),iy+ui_dp(26),ui_dp(8),ui_dp(3),0x20D890);
    gfx_fill_rect(ix+ui_dp(15),iy+ui_dp(22),ui_dp(3),ui_dp(4),0x20D890);
    gfx_fill_rect(ix+ui_dp(15),iy+ui_dp(29),ui_dp(3),ui_dp(4),0x20D890);
    gfx_fill_rect_rounded(ix+ui_dp(25),iy+ui_dp(31),ui_dp(20),ui_dp(5),ui_dp(3),0x20D890);
}
static void draw_brave_icon(int ix, int iy, int mode){
    int dw=DICON_W, dh=DICON_H;
    uint32_t bg=(mode>=1)?0x1A2840:0x141E2E, bdr=(mode==1)?0x38BDF8:(mode==2)?0x58D8FF:0x2A3A55;
    gfx_fill_rect_rounded(ix,iy,dw,dh,ui_dp(8),bg);
    gfx_draw_rect_rounded(ix,iy,dw,dh,ui_dp(8),bdr);
    int cx=ix+dw/2, sy=iy+ui_dp(8);
    gfx_fill_rect(cx-ui_dp(18),sy,ui_dp(36),ui_dp(34),0xFB542B);
    gfx_fill_ellipse(cx,sy+ui_dp(34),ui_dp(18),ui_dp(9),0xFB542B);
    gfx_fill_rect(cx-ui_dp(13),sy+ui_dp(4),ui_dp(26),ui_dp(12),0x4C54D2);
    for(int k=0;k<5;k++) gfx_fill_rect(cx-ui_dp(12)+k,sy+ui_dp(18)+k*2,ui_dp(24)-k*2,ui_dp(2),0xFFFFFF);
}
static void draw_dicon(int i, int mode){
    int ix=g_dicons[i].x, iy=g_dicons[i].y;
    if(g_dicons[i].app_idx==0) draw_term_icon(ix,iy,mode);
    else                        draw_brave_icon(ix,iy,mode);
    const char *nm=g_apps[g_dicons[i].app_idx].name;
    int tw=font_atlas_str_w(nm,12);
    int lx=ix+(DICON_W-tw)/2, ly=iy+DICON_H+ui_dp(4);
    uint32_t lbg=(mode==2)?0x2A1A80:(mode==1)?0x1A1060:0x00000050;
    gfx_fill_rect_rounded(lx-ui_dp(5),ly-ui_dp(2),tw+ui_dp(10),font_atlas_glyph_h(12)+ui_dp(4),ui_dp(4),lbg);
    font_atlas_draw_str(lx,ly,nm,(mode>=1)?0xE8F0FF:0xC8D8F0,0xFF000000,12);
}
static int dicon_at(int mx, int my){
    for(int i=0;i<DICON_COUNT;i++){
        int ix=g_dicons[i].x, iy=g_dicons[i].y;
        if(mx>=ix&&mx<ix+DICON_W&&my>=iy&&my<iy+DICON_H+DICON_LABEL_H) return i;
    }
    return -1;
}

/* ── Repaint region (taskbar popup close callback) ───────────────────────── */
static void desktop_repaint_region(int x, int y, int w, int h){
    int clip_h=g_sh-TASKBAR_H;
    if(y+h>clip_h) h=clip_h-y;
    if(h<=0) return;
    desk_push();
    draw_wallpaper(); draw_watermark();
    for(int i=0;i<DICON_COUNT;i++) draw_dicon(i,0);
    desk_pop();
    (void)x; (void)y; (void)w;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Running app tracking + taskbar left area
 * ═══════════════════════════════════════════════════════════════════════════ */
#define MAX_RUNNING   6
#define RUN_BTN_W   ui_dp(126)
#define RUN_BTN_GAP ui_dp(4)
#define RUN_START_X ui_dp(68)

typedef struct{ int app_idx; wm_window_t *win; } runapp_t;
static runapp_t g_running[MAX_RUNNING];
static int      g_nrunning = 0;

/* Search bar state */
#define SRCH_BAR_W  ui_dp(210)
static char g_sq[64];   /* search query */
static int  g_sqlen = 0;
static int  g_srch_cur = 0;   /* cursor position (0..g_sqlen) */
static int  g_srch_focused = 0;
static int  g_srch_res[APP_COUNT];
static int  g_srch_nres = 0;
static int  g_srch_sel  = 0;
static int  g_srch_popup = 0;

/* search bar x = left of search box (placed before tray, ~490px from right at 720p) */
#define SRCH_X  (g_sw - ui_dp(490))

static void srch_filter(void){
    g_srch_nres=0;
    for(int i=0;i<APP_COUNT;i++){
        if(g_sqlen==0){g_srch_res[g_srch_nres++]=i; continue;}
        const char *nm=g_apps[i].name; int ok=1;
        for(int k=0;k<g_sqlen;k++){
            char a=nm[k],b=g_sq[k];
            if(!a){ok=0;break;}
            if(a>='A'&&a<='Z')a=(char)(a+32); if(b>='A'&&b<='Z')b=(char)(b+32);
            if(a!=b){ok=0;break;}
        }
        if(ok) g_srch_res[g_srch_nres++]=i;
    }
    if(g_srch_sel>=g_srch_nres) g_srch_sel=g_srch_nres>0?0:-1;
}

/* Forward */
static void draw_taskbar_area(void);
static void launch_app(int idx);

static void runapp_on_close(int win_id){
    for(int i=0;i<g_nrunning;i++){
        if(g_running[i].win && g_running[i].win->id==win_id){
            for(int j=i;j<g_nrunning-1;j++) g_running[j]=g_running[j+1];
            g_nrunning--;
            draw_taskbar_area();
            return;
        }
    }
}

static void launch_app(int idx){
    /* Already running? restore + raise */
    for(int i=0;i<g_nrunning;i++){
        if(g_running[i].app_idx==idx && g_running[i].win){
            wm_restore(g_running[i].win); wm_raise(g_running[i].win); return;
        }
    }
    if(g_nrunning>=MAX_RUNNING) return;
    wm_window_t *win=g_apps[idx].launch(g_sw,g_sh,TASKBAR_H);
    if(!win) return;
    win->on_close_notify=runapp_on_close;
    g_running[g_nrunning].app_idx=idx;
    g_running[g_nrunning].win=win;
    g_nrunning++;
    draw_taskbar_area();
    compositor_flush();   /* show window immediately, don't wait for loop */
}

/* ── Draw taskbar left+center area (running apps + search bar) ────────────── */
static void draw_taskbar_area(void){
    int TY=g_sh-TASKBAR_H;
    int TW=SRCH_X-2;   /* available width before search bar */

    /* Background */
    gfx_fill_rect(0,TY,TW+SRCH_BAR_W+8,TASKBAR_H,0x090D17);

    /* Logo button */
    gfx_fill_rect_rounded(6,TY+6,52,TASKBAR_H-12,8,0x18103A);
    int fh=font_atlas_glyph_h(12); if(fh<=0) fh=14;
    font_atlas_draw_str(14,TY+(TASKBAR_H-fh)/2,"Oc",0x7040FF,0x18103A,12);

    /* Running app buttons */
    int bx=RUN_START_X;
    for(int i=0;i<g_nrunning;i++){
        runapp_t *ra=&g_running[i];
        if(!ra->win) continue;
        int minimized=ra->win->minimized||!ra->win->visible;
        uint32_t bg = minimized?0x0E1520:0x162030;
        uint32_t fg = minimized?0x506070:0xB0C8E8;
        uint32_t bdr= minimized?0x1A2535:0x2A4060;
        gfx_fill_rect_rounded(bx,TY+5,RUN_BTN_W,TASKBAR_H-10,7,bg);
        gfx_draw_rect_rounded(bx,TY+5,RUN_BTN_W,TASKBAR_H-10,7,bdr);
        /* Color dot */
        gfx_fill_ellipse(bx+11,TY+TASKBAR_H/2,4,4,g_apps[ra->app_idx].icon_color);
        /* Name */
        font_atlas_draw_str(bx+20,TY+(TASKBAR_H-fh)/2,
                            g_apps[ra->app_idx].name,fg,bg,11);
        /* Active indicator bar */
        if(!minimized)
            gfx_fill_rect(bx+RUN_BTN_W/2-8,TY+TASKBAR_H-4,16,3,0x3A70C0);
        bx+=RUN_BTN_W+RUN_BTN_GAP;
    }

    /* Search bar */
    int SY=TY+7, SH=TASKBAR_H-14;
    uint32_t sbdr=g_srch_focused?0x4080C0:0x1E2D45;
    gfx_fill_rect_rounded(SRCH_X,SY,SRCH_BAR_W,SH,6,0x0C1420);
    gfx_draw_rect_rounded(SRCH_X,SY,SRCH_BAR_W,SH,6,sbdr);
    /* Search icon */
    gfx_fill_ellipse(SRCH_X+13,TY+TASKBAR_H/2,5,5,0x30506A);
    gfx_fill_rect(SRCH_X+16,TY+TASKBAR_H/2+3,4,2,0x30506A);
    /* Query text or placeholder */
    int ty2=TY+(TASKBAR_H-fh)/2;
    int tx0=SRCH_X+24;
    if(g_sqlen>0){
        font_atlas_draw_str(tx0,ty2,g_sq,0xA8C0D8,0x0C1420,11);
    } else {
        font_atlas_draw_str(tx0,ty2,"Search apps...",0x2A3E55,0x0C1420,11);
    }
    /* Blinking cursor — on for 40 ticks, off for 20 of every 60-tick cycle */
    if(g_srch_focused && (tick_count%60)<40){
        char pre[64]; int pi=0;
        while(pi<g_srch_cur){pre[pi]=g_sq[pi];pi++;} pre[pi]=0;
        int cx=tx0+font_atlas_str_w(pre,11);
        gfx_fill_rect(cx,ty2,2,fh,0x58A6FF);
    }
}

static void draw_search_popup(void){
    if(!g_srch_popup) return;
    srch_filter();
    if(g_srch_nres==0) return;
    int row_h=30, ph=g_srch_nres*row_h+8;
    int px=SRCH_X, py=g_sh-TASKBAR_H-ph-4;
    gfx_fill_rect_rounded(px+3,py+3,SRCH_BAR_W,ph,8,0x00000060);
    gfx_fill_rect_rounded(px,py,SRCH_BAR_W,ph,8,0x111A28);
    gfx_draw_rect_rounded(px,py,SRCH_BAR_W,ph,8,0x243040);
    int fh=font_atlas_glyph_h(12); if(fh<=0) fh=14;
    for(int i=0;i<g_srch_nres;i++){
        int ai=g_srch_res[i], ry=py+4+i*row_h;
        uint32_t bg=(i==g_srch_sel)?0x1A3A5C:0x111A28;
        if(i==g_srch_sel) gfx_fill_rect_rounded(px+4,ry,SRCH_BAR_W-8,row_h,5,bg);
        gfx_fill_ellipse(px+16,ry+row_h/2,4,4,g_apps[ai].icon_color);
        font_atlas_draw_str(px+26,ry+(row_h-fh)/2,
                            g_apps[ai].name,(i==g_srch_sel)?0xC8E0FF:0x7090B0,bg,12);
    }
}

static void close_search_popup(void){
    if(!g_srch_popup) return;
    g_srch_popup=0; g_sqlen=0; g_sq[0]='\0'; g_srch_focused=0;
    /* Repaint desktop area over the popup */
    desk_push();
    draw_wallpaper(); draw_watermark();
    for(int i=0;i<DICON_COUNT;i++) draw_dicon(i,0);
    desk_pop();
    draw_taskbar_area();
}

static void search_launch_sel(void){
    if(g_srch_sel<0||g_srch_sel>=g_srch_nres) return;
    int ai=g_srch_res[g_srch_sel];
    close_search_popup();
    launch_app(ai);
}

/* ── Run-app button hit test ─────────────────────────────────────────────── */
static int runapp_btn_at(int mx, int my){
    int TY=g_sh-TASKBAR_H;
    if(my<TY+5||my>=TY+TASKBAR_H-5) return -1;
    int bx=RUN_START_X;
    for(int i=0;i<g_nrunning;i++){
        if(!g_running[i].win) continue;
        if(mx>=bx&&mx<bx+RUN_BTN_W) return i;
        bx+=RUN_BTN_W+RUN_BTN_GAP;
    }
    return -1;
}

/* ── Search bar hit test ─────────────────────────────────────────────────── */
static int in_search_bar(int mx, int my){
    int TY=g_sh-TASKBAR_H;
    return (mx>=SRCH_X&&mx<SRCH_X+SRCH_BAR_W&&my>=TY&&my<TY+TASKBAR_H);
}
static int in_search_popup(int mx, int my){
    if(!g_srch_popup||g_srch_nres==0) return -1;
    int row_h=30, ph=g_srch_nres*row_h+8;
    int px=SRCH_X, py=g_sh-TASKBAR_H-ph-4;
    if(mx<px||mx>=px+SRCH_BAR_W||my<py||my>=py+ph) return -1;
    int i=(my-py-4)/row_h;
    return (i>=0&&i<g_srch_nres)?i:-1;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Context menu (right-click on desktop icons)
 * ═══════════════════════════════════════════════════════════════════════════ */
#define CTX_W     ui_dp(120)
#define CTX_ITEM_H ui_dp(30)
typedef struct{ int visible,x,y,app_idx,hov; } ctx_menu_t;
static ctx_menu_t g_ctx={0,0,0,-1,-1};

static void ctx_draw(void){
    if(!g_ctx.visible) return;
    int x=g_ctx.x, y=g_ctx.y, h=CTX_ITEM_H+10;
    gfx_fill_rect_rounded(x+2,y+2,CTX_W,h,6,0x00000040);
    gfx_fill_rect_rounded(x,y,CTX_W,h,6,0xFFFFFF);
    gfx_draw_rect_rounded(x,y,CTX_W,h,6,0xE2E8F0);
    int iy=y+5;
    uint32_t bg=(g_ctx.hov==0)?0xEFF8FF:0xFFFFFF;
    if(g_ctx.hov==0) gfx_fill_rect_rounded(x+4,iy,CTX_W-8,CTX_ITEM_H,5,bg);
    int fh=font_atlas_glyph_h(13); if(fh<=0) fh=14;
    font_atlas_draw_str(x+12,iy+(CTX_ITEM_H-fh)/2,"Open",
                        (g_ctx.hov==0)?0x0EA5E9:0x1E293B,bg,13);
}
static void ctx_close(void){
    if(!g_ctx.visible) return;
    g_ctx.visible=0;
    desktop_repaint_region(g_ctx.x-4,g_ctx.y-4,CTX_W+12,CTX_ITEM_H+18);
}
static void ctx_open(int mx, int my, int ai){
    ctx_close();
    int cx=mx, cy=my;
    if(cx+CTX_W>g_sw) cx=g_sw-CTX_W-4;
    if(cy+CTX_ITEM_H+10>g_sh-TASKBAR_H) cy=my-(CTX_ITEM_H+10);
    g_ctx.visible=1; g_ctx.x=cx; g_ctx.y=cy; g_ctx.app_idx=ai; g_ctx.hov=-1;
    ctx_draw();
}
static int ctx_item_at(int mx, int my){
    if(!g_ctx.visible) return -1;
    if(mx<g_ctx.x||mx>=g_ctx.x+CTX_W||my<g_ctx.y||my>=g_ctx.y+CTX_ITEM_H+10) return -1;
    return 0;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Main event loop
 * ═══════════════════════════════════════════════════════════════════════════ */
static void desktop_event_loop(void){
    int last_mx=mouse_get_x(), last_my=mouse_get_y();
    uint8_t last_btn=(uint8_t)mouse_get_buttons();
    int hov_icon=-1;
    int sel_icon=-1;          /* single-click selection                  */
    int dbl_icon=-1;          /* icon index of last click (double-click) */
    uint64_t dbl_tick=0;      /* tick_count at last icon click            */
    static uint8_t prev_btn=0;

    for(;;){
        int mx=mouse_get_x(), my=mouse_get_y();
        uint8_t btn=(uint8_t)mouse_get_buttons();
        int moved=(mx!=last_mx||my!=last_my||btn!=last_btn);

        if(moved){
            wm_handle_move(mx,my,btn);
            last_mx=mx; last_my=my; last_btn=btn;

            /* Context menu hover */
            if(g_ctx.visible){
                int ci=ctx_item_at(mx,my);
                if(ci!=g_ctx.hov){g_ctx.hov=ci;ctx_draw();}
            }

            /* Desktop icon hover */
            int ni=dicon_at(mx,my);
            if(ni!=hov_icon){
                desk_push();
                if(hov_icon>=0) draw_dicon(hov_icon, (hov_icon==sel_icon)?2:0);
                hov_icon=ni;
                if(hov_icon>=0) draw_dicon(hov_icon,1);
                desk_pop();
            }
        }

        /* ── Left click ── */
        if((btn&1)&&!(prev_btn&1)){
            /* Context menu */
            if(g_ctx.visible){
                int ci=ctx_item_at(mx,my);
                if(ci>=0){ int ai=g_ctx.app_idx; ctx_close(); launch_app(ai);
                           compositor_flush(); }
                else ctx_close();
                goto after_click;
            }

            /* Search popup */
            if(g_srch_popup){
                int ri=in_search_popup(mx,my);
                if(ri>=0){ g_srch_sel=ri; search_launch_sel();
                           compositor_flush(); goto after_click; }
                close_search_popup();
                goto after_click;
            }

            /* Search bar click → focus + position cursor from click x */
            if(in_search_bar(mx,my)){
                g_srch_focused=1; g_srch_popup=1;
                int rel=mx-(SRCH_X+24);
                g_srch_cur=0;
                for(int i=1;i<=g_sqlen;i++){
                    char tmp[64]; for(int j=0;j<i;j++) tmp[j]=g_sq[j]; tmp[i]=0;
                    if(font_atlas_str_w(tmp,11)>rel) break;
                    g_srch_cur=i;
                }
                srch_filter(); draw_taskbar_area(); draw_search_popup();
                goto after_click;
            }

            /* Run-app button click */
            int ri=runapp_btn_at(mx,my);
            if(ri>=0){
                runapp_t *ra=&g_running[ri];
                if(ra->win){
                    if(ra->win->minimized||!ra->win->visible){ wm_restore(ra->win); wm_raise(ra->win); }
                    else wm_minimize(ra->win);
                    draw_taskbar_area();
                    compositor_flush();
                }
                goto after_click;
            }

            /* Desktop icon: single click = select, double click = open */
            int di=dicon_at(mx,my);
            if(di>=0){
                int prev_sel=sel_icon;
                int is_dbl=(di==dbl_icon)&&((tick_count-dbl_tick)<=30);

                /* Update selection */
                sel_icon=di;
                dbl_icon=di;
                dbl_tick=tick_count;

                desk_push();
                if(prev_sel>=0 && prev_sel!=di) draw_dicon(prev_sel,0);
                draw_dicon(sel_icon,2);   /* 2 = selected state */
                desk_pop();

                if(is_dbl){ launch_app(g_dicons[di].app_idx); compositor_flush(); }
                goto after_click;
            }

            /* Click on empty desktop → deselect */
            if(sel_icon>=0){
                int ps=sel_icon; sel_icon=-1; dbl_icon=-1;
                desk_push(); draw_dicon(ps,0); desk_pop();
            }

            /* WM click routing */
            wm_handle_click(mx,my,btn);
        }

        /* ── Right click ── */
        if((btn&2)&&!(prev_btn&2)){
            if(g_ctx.visible){ctx_close();goto after_click;}
            wm_handle_click(mx,my,2);
            int di=dicon_at(mx,my);
            if(di>=0){ctx_open(mx,my,g_dicons[di].app_idx);goto after_click;}
        }

        after_click:;
        prev_btn=btn;

        /* ── Keyboard ── */
        int c=kbd_poll();
        if(c!=-1){
            taskbar_handle_key(c);

            if(g_srch_popup){
                if(c==0x1B){ close_search_popup(); }
                else if(c=='\r'||c=='\n'){ search_launch_sel(); }
                else if(c==0x48){ if(g_srch_sel>0){g_srch_sel--;draw_search_popup();} }
                else if(c==0x50){ if(g_srch_sel<g_srch_nres-1){g_srch_sel++;draw_search_popup();} }
                else if((uint8_t)c==0x4B){ /* left arrow */
                    if(g_srch_cur>0){g_srch_cur--;draw_taskbar_area();}
                } else if((uint8_t)c==0x4D){ /* right arrow */
                    if(g_srch_cur<g_sqlen){g_srch_cur++;draw_taskbar_area();}
                } else if((c==8||c==127)&&g_srch_cur>0){
                    for(int i=g_srch_cur-1;i<g_sqlen-1;i++) g_sq[i]=g_sq[i+1];
                    g_sqlen--; g_srch_cur--; g_sq[g_sqlen]=0;
                    srch_filter(); draw_taskbar_area(); draw_search_popup();
                } else if(c>=32&&c<127&&g_sqlen<62){
                    for(int i=g_sqlen;i>g_srch_cur;i--) g_sq[i]=g_sq[i-1];
                    g_sq[g_srch_cur++]=(char)c; g_sqlen++; g_sq[g_sqlen]=0;
                    srch_filter(); draw_taskbar_area(); draw_search_popup();
                }
            } else if(c==0x1B&&g_ctx.visible){
                ctx_close();
            } else {
                wm_window_t *top=wm_get_top();
                if(top&&top->on_key) top->on_key(top->userdata,(char)c);
                else kshell_feed((char)c);
            }
        }

        /* ── Backspace acceleration (software repeat) ── */
        {
            static uint64_t bsp_since=0, bsp_last=0;
            if(g_srch_popup && g_srch_cur>0 && kbd_key_held(KBD_SC_BACKSPACE)){
                if(bsp_since==0){bsp_since=tick_count;bsp_last=tick_count;}
                uint64_t held=tick_count-bsp_since;
                uint64_t rate=(held>80)?1:(held>40)?3:9999;
                if(tick_count!=bsp_last && tick_count-bsp_last>=rate){
                    for(int i=g_srch_cur-1;i<g_sqlen-1;i++) g_sq[i]=g_sq[i+1];
                    g_sqlen--; g_srch_cur--; g_sq[g_sqlen]=0;
                    bsp_last=tick_count;
                    srch_filter(); draw_taskbar_area(); draw_search_popup();
                }
            } else { bsp_since=0; bsp_last=0; }
        }

        taskbar_tick();
        taskbar_handle_mouse(mx,my,btn);
        compositor_flush();
        sched_yield();
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Default folder tree
 * ═══════════════════════════════════════════════════════════════════════════ */
static void str_copy(char *d, const char *s, int max){
    int i=0; while(i<max-1&&s[i]){d[i]=s[i];i++;} d[i]=0;
}
static int str_len(const char *s){ int n=0; while(s[n]) n++; return n; }

static void default_folders(void){
    vnode_t *root=NULL;
    if(vfs_lookup("/",&root)!=0||!root) return;
    ramfs_mkdir(root,"System"); ramfs_mkdir(root,"Settings"); ramfs_mkdir(root,"Temp");
    vnode_t *users=ramfs_mkdir(root,"Users");
    const char *uname=g_wz_config.username;
    if(str_len(uname)==0) uname="user";
    char home[64]; str_copy(home,uname,64);
    vnode_t *hd=ramfs_mkdir(users,home);
    ramfs_mkdir(hd,"Desktop"); ramfs_mkdir(hd,"Downloads");
    ramfs_mkdir(hd,"Documents"); ramfs_mkdir(hd,"Pictures");
    serial_puts("[Desktop] Folder tree created.\n");
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Entry point
 * ═══════════════════════════════════════════════════════════════════════════ */
void desktop_start(void){
    g_sw=(int)fb_get_width();
    g_sh=(int)fb_get_height();

    /* Initialize scaled icon dimensions */
    DICON_W      = ui_dp(DICON_W_B);
    DICON_H      = ui_dp(DICON_H_B);
    DICON_LABEL_H= ui_dp(DICON_LABEL_H_B);
    g_dicons[0]  = (desk_icon_pos_t){0, ui_dp(DICON_COL_X_B), ui_dp(DICON_ROW1_Y_B)};
    g_dicons[1]  = (desk_icon_pos_t){1, ui_dp(DICON_COL_X_B),
                       ui_dp(DICON_ROW1_Y_B)+DICON_H+DICON_LABEL_H+ui_dp(DICON_GAP_B)};

    serial_puts("[Desktop] Starting.\n");
    default_folders();

    taskbar_init();
    taskbar_set_repaint_cb(desktop_repaint_region);
    net_init();

    /* Desktop surface (z=0, wallpaper) */
    g_desk_surf=surface_create(0,0,g_sw,g_sh-TASKBAR_H,0,BLEND_OPAQUE);
    if(!g_desk_surf) serial_puts("[Desktop] WARNING: desk surface alloc failed.\n");

    desk_push();
    draw_wallpaper(); draw_watermark();
    for(int i=0;i<DICON_COUNT;i++) draw_dicon(i,0);
    desk_pop();

    taskbar_draw();
    draw_taskbar_area();
    compositor_flush_full();

    gfx_cursor_show();
    kshell_init();

    serial_puts("[Desktop] Entering event loop.\n");
    desktop_event_loop();
}
