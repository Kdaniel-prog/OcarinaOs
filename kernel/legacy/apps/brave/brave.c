/*
 * kernel/apps/brave/brave.c — Brave Browser (kernel HTTP client)
 *
 * Uses WM surface (gfx_push_target) for correct compositor z-ordering.
 * URL bar at top, scrollable text body below.
 */

#include "brave.h"
#include "../../wm/wm.h"
#include "display/gfx.h"
#include "display/font_atlas.h"
#include "display/fb.h"
#include "platform/serial.h"
#include "../../kernel/net/tcpip.h"
#include <stdint.h>
#include <stddef.h>
#include "input/kbd.h"

/* ── Palette ─────────────────────────────────────────────────────────────── */
#define BR_BODY_BG   0x0D0F14
#define BR_BAR_BG    0x161A24
#define BR_BAR_FG    0xC8D8F0
#define BR_ACCENT    0xFB542B
#define BR_LINK      0x58A6FF
#define BR_STATUS    0x5A6A7A
#define BR_TXT_FG    0xBBCCDD
#define BR_BAR_H     34
#define BR_FONT_SZ   13
#define BR_LINES     60
#define BR_LINE_W    90
#define BR_BUF_SZ    8192

/* ── State ───────────────────────────────────────────────────────────────── */
typedef struct {
    char url[256]; int url_len; int url_cur; int url_focused;
    char status[80];
    char lines[BR_LINES][BR_LINE_W+1]; int nlines; int scroll;
    char body[BR_BUF_SZ];
} brave_st_t;

extern volatile uint64_t tick_count;

static brave_st_t   g_bs;
static wm_window_t *g_win = NULL;

/* ── Helpers ─────────────────────────────────────────────────────────────── */
static void br_scopy(char *d, const char *s, int max){
    int i=0; while(i<max-1&&s[i]){d[i]=s[i];i++;} d[i]=0;
}

static void brave_wrap(brave_st_t *s){
    s->nlines=0; int col=0; s->lines[0][0]='\0';
    for(int i=0;s->body[i]&&s->nlines<BR_LINES-1;i++){
        char c=s->body[i];
        if(c=='\n'||col>=BR_LINE_W){
            s->lines[s->nlines][col]='\0'; s->nlines++; col=0;
            s->lines[s->nlines][0]='\0';
            if(c=='\n') continue;
        }
        s->lines[s->nlines][col++]=c;
    }
    if(col>0){s->lines[s->nlines][col]='\0'; s->nlines++;}
}

static void brave_parse_url(const char *url, char *host, int hmax, char *path, int pmax){
    const char *p=url;
    if(p[0]=='h'&&p[1]=='t'&&p[2]=='t'&&p[3]=='p'){
        p+=4; if(p[0]==':') p++;
        if(p[0]=='/'&&p[1]=='/') p+=2;
    }
    int hi=0; while(*p&&*p!='/'&&hi<hmax-1) host[hi++]=*p++; host[hi]='\0';
    if(!*p){path[0]='/';path[1]='\0';}
    else{ int pi=0; while(*p&&pi<pmax-1) path[pi++]=*p++; path[pi]='\0'; }
}

/* ── Redraw ──────────────────────────────────────────────────────────────── */
static void brave_redraw(void){
    wm_window_t *w=g_win;
    if(!w||!w->surface) return;

    gfx_push_target(w->surface->pixels, w->x, w->y, w->w, w->h);

    int wx=w->x, wy=w->y, ww=w->w, wh=w->h;
    int fh=font_atlas_glyph_h(BR_FONT_SZ); if(fh<=0) fh=16;
    int bar_y  = wy + WM_TITLEBAR_H;
    int body_y = bar_y + BR_BAR_H;
    int body_h = wh - WM_TITLEBAR_H - BR_BAR_H;

    /* URL bar */
    gfx_fill_rect(wx, bar_y, ww, BR_BAR_H, BR_BAR_BG);
    gfx_fill_rect(wx, bar_y+BR_BAR_H-1, ww, 1, 0x21262D);

    /* Shield icon */
    int sx=wx+10, sy=bar_y+9;
    gfx_fill_rect(sx, sy, 12, 10, BR_ACCENT);
    gfx_fill_ellipse(sx+6, sy+10, 6, 4, BR_ACCENT);
    gfx_fill_rect(sx+3, sy+2, 6, 4, 0x4C54D2);

    /* URL input */
    int url_x=wx+30, url_w=ww-30-60;
    uint32_t ub_col = g_bs.url_focused ? 0x0D2030 : 0x111520;
    uint32_t ub_bdr = g_bs.url_focused ? 0x3A80D0 : 0x2A3548;
    gfx_fill_rect_rounded(url_x, bar_y+7, url_w, 20, 5, ub_col);
    gfx_draw_rect_rounded(url_x, bar_y+7, url_w, 20, 5, ub_bdr);
    int fy=bar_y+7+(20-fh)/2;
    int tx0=url_x+6;
    font_atlas_draw_str(tx0, fy, g_bs.url, BR_BAR_FG, ub_col, BR_FONT_SZ);
    /* Blinking cursor */
    if(g_bs.url_focused && (tick_count%60)<40){
        char pre[256]; int pi=0;
        while(pi<g_bs.url_cur){pre[pi]=g_bs.url[pi];pi++;} pre[pi]=0;
        int cx=tx0+font_atlas_str_w(pre, BR_FONT_SZ);
        gfx_fill_rect(cx, fy, 2, fh, 0x58A6FF);
    }

    /* Go button */
    int gbx=wx+ww-56, gby=bar_y+7, gbw=50, gbh=20;
    gfx_fill_rect_rounded(gbx, gby, gbw, gbh, 5, 0x1A3A70);
    gfx_draw_rect_rounded(gbx, gby, gbw, gbh, 5, 0x3A70C0);
    int gw=font_atlas_str_w("Go",BR_FONT_SZ);
    font_atlas_draw_str(gbx+(gbw-gw)/2, gby+(gbh-fh)/2, "Go", 0xD0E8FF, 0x1A3A70, BR_FONT_SZ);

    /* Body */
    gfx_fill_rect(wx, body_y, ww, body_h, BR_BODY_BG);
    font_atlas_draw_str(wx+10, body_y+6, g_bs.status, BR_STATUS, BR_BODY_BG, 11);

    int visible=(body_h-22)/fh;
    for(int i=0;i<visible;i++){
        int li=g_bs.scroll+i; if(li>=g_bs.nlines) break;
        font_atlas_draw_str(wx+10, body_y+20+i*fh, g_bs.lines[li], BR_TXT_FG, BR_BODY_BG, BR_FONT_SZ);
    }

    gfx_pop_target();
    surface_mark_dirty(w->surface);
}

/* ── Fetch ───────────────────────────────────────────────────────────────── */
static void brave_fetch(void){
    brave_st_t *s=&g_bs;
    if(!net_ready()){ br_scopy(s->status,"No network.",80); brave_redraw(); return; }
    br_scopy(s->status,"Connecting...",80);
    s->nlines=0; s->scroll=0; brave_redraw();

    char host[128],path[128];
    brave_parse_url(s->url,host,128,path,128);
    serial_puts("[Brave] GET "); serial_puts(host); serial_puts(path); serial_puts("\n");

    int n=net_http_get(host,path,s->body,BR_BUF_SZ-1);
    if(n<0){ br_scopy(s->status,"Connection failed.",80); s->nlines=0; }
    else {
        s->body[n]='\0'; brave_wrap(s);
        char st[80]; int si=0;
        const char *ok="OK ";
        for(int k=0;ok[k];k++) st[si++]=ok[k];
        /* append byte count */
        int v=n; char tmp[12]; int ti=0;
        if(v==0){tmp[ti++]='0';}
        else{char rev[12];int ri=0;while(v){rev[ri++]='0'+(v%10);v/=10;}while(ri>0)tmp[ti++]=rev[--ri];}
        for(int k=0;k<ti;k++) st[si++]=tmp[k];
        const char *sfx=" bytes"; for(int k=0;sfx[k];k++) st[si++]=sfx[k];
        st[si]='\0';
        br_scopy(s->status,st,80);
    }
    brave_redraw();
}

/* ── Event callbacks ─────────────────────────────────────────────────────── */
static void brave_click(void *ud, int x, int y, int btn){
    (void)ud; if(btn!=1) return;
    wm_window_t *w=g_win; if(!w) return;
    int wx=w->x,wy=w->y,ww=w->w,wh=w->h;
    int bar_y=wy+WM_TITLEBAR_H;
    int body_y=bar_y+BR_BAR_H, body_h=wh-WM_TITLEBAR_H-BR_BAR_H;
    int fh=font_atlas_glyph_h(BR_FONT_SZ); if(fh<=0) fh=16;

    /* Go button */
    int gbx=wx+ww-56,gby=bar_y+7,gbw=50,gbh=20;
    if(x>=gbx&&x<gbx+gbw&&y>=gby&&y<gby+gbh){brave_fetch();return;}

    /* URL bar click → focus + position cursor */
    int url_x=wx+30,url_w=ww-30-60;
    if(x>=url_x&&x<url_x+url_w&&y>=bar_y+7&&y<bar_y+27){
        g_bs.url_focused=1;
        int rel=x-(url_x+6);
        g_bs.url_cur=0;
        for(int i=1;i<=g_bs.url_len;i++){
            char tmp[256]; for(int j=0;j<i;j++) tmp[j]=g_bs.url[j]; tmp[i]=0;
            if(font_atlas_str_w(tmp,BR_FONT_SZ)>rel) break;
            g_bs.url_cur=i;
        }
        brave_redraw(); return;
    }

    /* Scroll body */
    int visible=(body_h-22)/fh;
    if(x>=wx&&x<wx+ww&&y>=body_y&&y<body_y+body_h){
        if(y<body_y+body_h/2){if(g_bs.scroll>0){g_bs.scroll--;brave_redraw();}}
        else{if(g_bs.scroll+visible<g_bs.nlines){g_bs.scroll++;brave_redraw();}}
    }
}

static void brave_key(void *ud, char c){
    (void)ud;
    /* Scroll body with up/down arrows */
    if((uint8_t)c==0x48){if(g_bs.scroll>0){g_bs.scroll--;brave_redraw();}return;}
    if((uint8_t)c==0x50){
        wm_window_t *w=g_win;
        if(w){int body_h=w->h-WM_TITLEBAR_H-BR_BAR_H;int fh=font_atlas_glyph_h(BR_FONT_SZ);if(fh<=0)fh=16;
              int vis=(body_h-22)/fh;if(g_bs.scroll+vis<g_bs.nlines){g_bs.scroll++;brave_redraw();}}
        return;
    }
    /* Left/right arrows move cursor in URL bar */
    if((uint8_t)c==0x4B){if(g_bs.url_cur>0){g_bs.url_cur--;brave_redraw();}return;}
    if((uint8_t)c==0x4D){if(g_bs.url_cur<g_bs.url_len){g_bs.url_cur++;brave_redraw();}return;}

    g_bs.url_focused=1;
    if(c=='\r'||c=='\n'){brave_fetch();}
    else if(c=='\b'||c==127){
        if(g_bs.url_cur>0){
            for(int i=g_bs.url_cur-1;i<g_bs.url_len-1;i++) g_bs.url[i]=g_bs.url[i+1];
            g_bs.url_len--; g_bs.url_cur--; g_bs.url[g_bs.url_len]='\0';
            brave_redraw();
        }
        /* Software backspace acceleration */
        {
            static uint64_t bsp_since=0, bsp_last=0;
            if(kbd_key_held(KBD_SC_BACKSPACE) && g_bs.url_cur>0){
                if(bsp_since==0){bsp_since=tick_count;bsp_last=tick_count;}
                uint64_t held=tick_count-bsp_since;
                uint64_t rate=(held>80)?1:(held>40)?3:9999;
                if(tick_count!=bsp_last && tick_count-bsp_last>=rate){
                    for(int i=g_bs.url_cur-1;i<g_bs.url_len-1;i++) g_bs.url[i]=g_bs.url[i+1];
                    g_bs.url_len--; g_bs.url_cur--; g_bs.url[g_bs.url_len]='\0';
                    bsp_last=tick_count; brave_redraw();
                }
            } else { bsp_since=0; bsp_last=0; }
        }
    }
    else if(c>=32&&g_bs.url_len<255){
        for(int i=g_bs.url_len;i>g_bs.url_cur;i--) g_bs.url[i]=g_bs.url[i-1];
        g_bs.url[g_bs.url_cur++]=c; g_bs.url_len++; g_bs.url[g_bs.url_len]='\0';
        brave_redraw();
    }
}

static void brave_on_close(void *ud){ (void)ud; g_win=NULL; }

/* ── Public launch ───────────────────────────────────────────────────────── */
wm_window_t *app_brave_launch(int sw, int sh, int tbh){
    if(g_win&&g_win->visible){ wm_restore(g_win); wm_raise(g_win); return g_win; }

    int ww=sw*80/100, wh=sh*78/100;
    int wx=(sw-ww)/2, wy=(sh-tbh-wh)/2;
    if(wy<10) wy=10;

    wm_window_t *w=wm_open("Brave Browser", wx, wy, ww, wh, 0);
    if(!w) return NULL;

    g_win=w;
    g_bs.url_len=0; g_bs.url_cur=0; g_bs.nlines=0; g_bs.scroll=0; g_bs.url_focused=1;
    const char *def="http://example.com/";
    int k=0; while(def[k]){g_bs.url[k]=def[k];k++;} g_bs.url[k]='\0'; g_bs.url_len=k; g_bs.url_cur=k;
    br_scopy(g_bs.status,"Type a URL and press Enter or click Go.",80);
    g_bs.body[0]='\0';

    w->userdata  = &g_bs;
    w->on_key    = brave_key;
    w->on_click  = brave_click;
    w->on_close  = brave_on_close;
    w->on_resize = (void(*)(void*))brave_redraw;

    brave_redraw();
    serial_puts("[Brave] Opened.\n");
    return w;
}
