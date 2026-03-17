/*
 * kernel/apps/terminal/terminal.c — OcarinaOs Terminal
 *
 * Full-screen terminal emulator window.
 * - Uses WM surface (gfx_push_target) for proper compositor integration.
 * - Hooks fb_set_char_hook to capture kshell/kernel output.
 * - Dark "GitHub dark" theme.
 * - WM title bar provides close (X) and minimize (_) buttons.
 */

#include "terminal.h"
#include "../../wm/wm.h"
#include "display/gfx.h"
#include "display/font_atlas.h"
#include "display/fb.h"
#include "platform/serial.h"
#include "../../kernel/shell/kshell.h"
#include <stdint.h>
#include <stddef.h>

/* ── Palette ─────────────────────────────────────────────────────────────── */
#define T_BG         0x0D1117
#define T_FG         0xC9D1D9
#define T_PROMPT_BG  0x080C12
#define T_PROMPT_FG  0xC9D1D9
#define T_CURSOR     0x58A6FF
#define T_BORDER     0x21262D
#define T_PROMPT_H   30
#define T_PAD_X      14
#define T_PAD_Y       8
#define T_FONT_SZ    13
#define T_SCROLLBACK 300
#define T_MAX_COLS   200

/* ── State ───────────────────────────────────────────────────────────────── */
typedef struct {
    char buf[T_SCROLLBACK][T_MAX_COLS + 1];
    int  n;           /* lines stored */
    char input[T_MAX_COLS + 1];
    int  input_len;
    int  cursor;      /* caret in input */
} term_st_t;

static term_st_t    g_ts;
static wm_window_t *g_win = NULL;

/* ── Helpers ─────────────────────────────────────────────────────────────── */
static void t_scopy(char *d, const char *s, int max){
    int i=0; while(i<max-1&&s[i]){d[i]=s[i];i++;} d[i]=0;
}

static void term_append(const char *txt){
    if(g_ts.n >= T_SCROLLBACK){
        for(int i=0;i<T_SCROLLBACK-1;i++) t_scopy(g_ts.buf[i],g_ts.buf[i+1],T_MAX_COLS+1);
        g_ts.n = T_SCROLLBACK-1;
    }
    t_scopy(g_ts.buf[g_ts.n++], txt, T_MAX_COLS+1);
}

/* ── Redraw into WM surface ──────────────────────────────────────────────── */
static void term_redraw(void){
    wm_window_t *w = g_win;
    if(!w || !w->surface) return;

    gfx_push_target(w->surface->pixels, w->x, w->y, w->w, w->h);

    int wx=w->x, wy=w->y, ww=w->w, wh=w->h;
    int fh = font_atlas_glyph_h(T_FONT_SZ);
    if(fh<=0) fh=16;

    int text_y0 = wy + WM_TITLEBAR_H;
    int text_h  = wh - WM_TITLEBAR_H - T_PROMPT_H;
    int rows    = (text_h - T_PAD_Y*2) / fh;
    if(rows<1) rows=1;

    /* Clear text area */
    gfx_fill_rect(wx, text_y0, ww, text_h, T_BG);

    /* Render last `rows` lines */
    int first = g_ts.n - rows;
    if(first<0) first=0;
    for(int i=0; i<rows && (first+i)<g_ts.n; i++){
        int ly = text_y0 + T_PAD_Y + i*fh;
        font_atlas_draw_str(wx+T_PAD_X, ly, g_ts.buf[first+i], T_FG, T_BG, T_FONT_SZ);
    }

    /* Prompt bar */
    int py = wy + wh - T_PROMPT_H;
    gfx_fill_rect(wx, py, ww, T_PROMPT_H, T_PROMPT_BG);
    gfx_fill_rect(wx, py, ww, 1, T_BORDER);

    /* Build prompt string: "$ input" */
    char disp[T_MAX_COLS+4];
    int  di=0;
    disp[di++]='$'; disp[di++]=' ';
    for(int k=0;g_ts.input[k]&&di<T_MAX_COLS+2;k++) disp[di++]=g_ts.input[k];
    disp[di]='\0';

    int ty = py + (T_PROMPT_H - fh)/2;
    font_atlas_draw_str(wx+T_PAD_X, ty, disp, T_PROMPT_FG, T_PROMPT_BG, T_FONT_SZ);

    /* Cursor block */
    int cw = font_atlas_str_w(disp, T_FONT_SZ);
    gfx_fill_rect(wx+T_PAD_X+cw, ty, 8, fh, T_CURSOR);

    gfx_pop_target();
    surface_mark_dirty(w->surface);
}

/* ── fb hook — captures kshell/kernel char output ────────────────────────── */
static char g_line_buf[T_MAX_COLS+1];
static int  g_line_pos = 0;

static void term_fb_hook(char c){
    if(c=='\n'||c=='\r'){
        g_line_buf[g_line_pos]='\0';
        term_append(g_line_buf);
        g_line_pos=0; g_line_buf[0]='\0';
        term_redraw();
    } else if(c=='\b'||c==127){
        if(g_line_pos>0){ g_line_pos--; g_line_buf[g_line_pos]='\0'; }
    } else if(c=='\f'){
        g_ts.n=0; g_line_pos=0; g_line_buf[0]='\0';
        term_redraw();
    } else if(c>=32&&c<127&&g_line_pos<T_MAX_COLS){
        g_line_buf[g_line_pos++]=c;
        g_line_buf[g_line_pos]='\0';
    }
}

/* ── Key callback ────────────────────────────────────────────────────────── */
static void term_key(void *ud, char c){
    (void)ud;
    term_st_t *s = &g_ts;

    if(c=='\r'||c=='\n'){
        char echo[T_MAX_COLS+4]; int ei=0;
        echo[ei++]='$'; echo[ei++]=' ';
        for(int k=0;s->input[k]&&ei<T_MAX_COLS+2;k++) echo[ei++]=s->input[k];
        echo[ei]='\0';
        term_append(echo);
        for(int k=0;k<s->input_len;k++) kshell_feed(s->input[k]);
        kshell_feed('\n');
        s->input_len=0; s->input[0]='\0'; s->cursor=0;
        term_redraw();
    } else if(c=='\b'||c==127){
        if(s->cursor>0){
            for(int k=s->cursor-1;k<s->input_len-1;k++) s->input[k]=s->input[k+1];
            s->input_len--; s->cursor--; s->input[s->input_len]='\0';
            term_redraw();
        }
    } else if((uint8_t)c==0x4B){ /* left */
        if(s->cursor>0){ s->cursor--; term_redraw(); }
    } else if((uint8_t)c==0x4D){ /* right */
        if(s->cursor<s->input_len){ s->cursor++; term_redraw(); }
    } else if(c>='a'&&c<='z'&&s->input_len<T_MAX_COLS){
        /* printable */
        for(int k=s->input_len;k>s->cursor;k--) s->input[k]=s->input[k-1];
        s->input[s->cursor++]=c; s->input_len++; s->input[s->input_len]='\0';
        term_redraw();
    } else if(c>=32&&(uint8_t)c<127&&s->input_len<T_MAX_COLS){
        for(int k=s->input_len;k>s->cursor;k--) s->input[k]=s->input[k-1];
        s->input[s->cursor++]=c; s->input_len++; s->input[s->input_len]='\0';
        term_redraw();
    }
}

/* ── Close callback ──────────────────────────────────────────────────────── */
static void term_on_close(void *ud){
    (void)ud;
    fb_set_char_hook(NULL);
    fb_set_silent(1);
    g_win = NULL;
    serial_puts("[Terminal] Window closed.\n");
}

/* ── Public launch ───────────────────────────────────────────────────────── */
wm_window_t *app_terminal_launch(int sw, int sh, int tbh){
    /* If already open and visible, restore + raise */
    if(g_win && g_win->visible){
        wm_restore(g_win);
        wm_raise(g_win);
        return g_win;
    }

    int margin = 20;
    int ww = sw - margin*2;
    int wh = sh - tbh - margin*2;
    wm_window_t *w = wm_open("Terminal", margin, margin, ww, wh, 0);
    if(!w) return NULL;

    g_win = w;
    w->userdata = &g_ts;
    w->on_key    = term_key;
    w->on_close  = term_on_close;
    w->on_resize = (void(*)(void*))term_redraw;

    /* Init state */
    g_ts.n=0; g_ts.input_len=0; g_ts.input[0]='\0'; g_ts.cursor=0;
    g_line_pos=0; g_line_buf[0]='\0';

    term_append("OcarinaOs Terminal");
    term_append("Type commands and press Enter.");
    term_append("");

    term_redraw();

    /* Hook kernel output to this terminal */
    fb_set_char_hook(term_fb_hook);
    fb_set_silent(0);

    serial_puts("[Terminal] Opened.\n");
    return w;
}
