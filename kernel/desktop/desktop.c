/*
 * desktop.c — OcarinaOs  (Phase 14)
 *
 * CHANGED vs Phase 13:
 *  - kshell_run() is GONE from desktop_start().
 *  - Replaced with an event-driven main loop:
 *      while(1) { process_mouse | process_kb | kshell_tick | sched_yield }
 *  - kbd_poll() (non-blocking) drives the shell — no more hlt-spin blocking
 *    the WM and mouse cursor.
 *  - desktop_on_click now also routes WM hit-test first (title bar drag, close
 *    button) before checking taskbar — fixes windows being unclickable.
 *  - draw_taskbar_btn_hover() highlights button under cursor each frame.
 *  - gfx_cursor_show() called once after full desktop repaint so the cursor
 *    is always on top.
 */

#include "desktop.h"
#include "terminal.h"
#include "apps.h"
#include "partmgr.h"
#include "display/fb.h"
#include "display/gfx.h"
#include "platform/serial.h"
#include "input/mouse.h"
#include "input/kbd.h"
#include "../../kernel/wm/wm.h"
#include "../../kernel/shell/kshell.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/gui/event.h"
#include "../../kernel/gui/compositor.h"
#include "../../kernel/gui/taskbar.h"
#include <stdint.h>

/* ── Palette ─────────────────────────────────────────────────────────────── */
#define COL_DESKTOP_BG   0x0D1117
#define COL_DOT          0x131C27
#define COL_TASKBAR_BG   0x090D12
#define COL_TASKBAR_TOP  0x1A2A3A   /* 1-px separator line                  */
#define COL_BTN_BG       0x0F1923
#define COL_BTN_HOVER    0x162435
#define COL_BTN_FG       0x7AADCC
#define COL_BTN_BORDER   0x1E3248
#define COL_LOGO_BG      0x001830
#define COL_LOGO_FG      0x00D4FF
#define COL_LOGO_BORDER  0x004466
#define COL_WATERMARK    0x111922
#define COL_CLOCK_FG     0x3A8ABB

/* ── Taskbar geometry ────────────────────────────────────────────────────── */
/* TASKBAR_H is defined in taskbar.h (48) — do not redefine here */
#define BTN_W       88
#define BTN_H       20
#define BTN_PAD_Y    4
#define BTN_GAP      4
#define BTN_COUNT    6

/* ── Screen size (cached at start) ──────────────────────────────────────── */
static int g_sw = 0;
static int g_sh = 0;

/* ── Button descriptors ──────────────────────────────────────────────────── */
typedef struct { const char *label; int x; } btn_t;
static btn_t g_btns[BTN_COUNT] = {
    { "OcarinaOs", 0 },
    { "Terminal",  0 },
    { "Files",     0 },
    { "Editor",    0 },
    { "SysInfo",   0 },
    { "Disk",      0 },
};

static int g_hovered_btn = -1;   /* which taskbar button the cursor is over */

/* ── Helpers ─────────────────────────────────────────────────────────────── */
static int dt_slen(const char *s) { int n = 0; while (s[n]) n++; return n; }

extern volatile uint64_t tick_count;

static void int_to_str2(int v, char *out) {
    out[0] = '0' + (v / 10) % 10;
    out[1] = '0' + v % 10;
    out[2] = '\0';
}

static void draw_clock(void) {
    uint64_t secs = tick_count / 100;
    int hh = (int)((secs / 3600) % 24);
    int mm = (int)((secs / 60) % 60);
    int ss = (int)(secs % 60);
    char buf[9]; /* HH:MM:SS */
    char tmp[3];
    int_to_str2(hh, tmp); buf[0]=tmp[0]; buf[1]=tmp[1]; buf[2]=':';
    int_to_str2(mm, tmp); buf[3]=tmp[0]; buf[4]=tmp[1]; buf[5]=':';
    int_to_str2(ss, tmp); buf[6]=tmp[0]; buf[7]=tmp[1]; buf[8]='\0';
    int ty = g_sh - TASKBAR_H;
    int cx = g_sw - (int)dt_slen(buf) * 9 - 8;
    int cy = ty + (TASKBAR_H - 8) / 2;
    gfx_fill_rect(cx - 2, ty + 1, (int)dt_slen(buf) * 9 + 4, TASKBAR_H - 2, COL_TASKBAR_BG);
    fb_draw_str_at(cx, cy, buf, COL_CLOCK_FG, COL_TASKBAR_BG);
}

/* ── Desktop background (purple-dark gradient, Ubuntu-inspired) ───────────── */
#define DESK_BG_TOP  0x1A0830   /* deep purple top    */
#define DESK_BG_BOT  0x080F1C   /* near-black bottom  */
static void draw_desktop_bg(void) {
    int dh = g_sh - TASKBAR_H;
    gfx_fill_gradient_v(0, 0, g_sw, dh, DESK_BG_TOP, DESK_BG_BOT);
    /* Subtle dot grid — every 24 px */
    for (int y = 0; y < dh; y += 24)
        for (int x = 0; x < g_sw; x += 24)
            gfx_fill_rect(x, y, 1, 1, COL_DOT);
}

static void draw_watermark(void) {
    const char *txt = "OcarinaOs";
    int wx = g_sw - dt_slen(txt) * 9 - 12;
    int wy = g_sh - TASKBAR_H - 16;
    fb_draw_str_at(wx, wy, txt, COL_WATERMARK, COL_DESKTOP_BG);
}

/* ── Taskbar ──────────────────────────────────────────────────────────────── */
static void draw_btn(int i, int hover) {
    int ty  = g_sh - TASKBAR_H;
    int bx  = g_btns[i].x;
    int by  = ty + BTN_PAD_Y;
    int is_logo = (i == 0);

    uint32_t bg     = is_logo ? COL_LOGO_BG
                    : hover   ? COL_BTN_HOVER
                    :           COL_BTN_BG;
    uint32_t fg     = is_logo ? COL_LOGO_FG : COL_BTN_FG;
    uint32_t border = is_logo ? COL_LOGO_BORDER : COL_BTN_BORDER;

    gfx_fill_rect(bx,     by,     BTN_W,     BTN_H,     bg);
    gfx_draw_rect(bx,     by,     BTN_W,     BTN_H,     border);

    /* Inner highlight line at top of button */
    if (!is_logo)
        gfx_fill_rect(bx + 1, by + 1, BTN_W - 2, 1,
                      hover ? 0x1E3A5A : 0x131F2E);

    int lw = dt_slen(g_btns[i].label) * 9;
    int lx = bx + (BTN_W - lw) / 2;
    int ly = by + (BTN_H - 8) / 2;
    fb_draw_str_at(lx, ly, g_btns[i].label, fg, bg);
}

static void draw_taskbar(void) {
    int ty = g_sh - TASKBAR_H;

    /* Background */
    gfx_fill_rect(0, ty, g_sw, TASKBAR_H, COL_TASKBAR_BG);
    /* Top separator */
    gfx_fill_rect(0, ty, g_sw, 1, COL_TASKBAR_TOP);

    /* Layout button positions */
    int bx = BTN_GAP;
    for (int i = 0; i < BTN_COUNT; i++) {
        g_btns[i].x = bx;
        bx += BTN_W + BTN_GAP;
    }

    /* Draw all buttons */
    for (int i = 0; i < BTN_COUNT; i++)
        draw_btn(i, 0);

    /* Clock on the right */
    draw_clock();
}

/* Called from the main loop when the mouse moves over the taskbar */
static void update_taskbar_hover(int mx, int my) {
    int ty = g_sh - TASKBAR_H;
    int new_hover = -1;

    if (my >= ty && my < ty + TASKBAR_H) {
        for (int i = 0; i < BTN_COUNT; i++) {
            if (mx >= g_btns[i].x && mx < g_btns[i].x + BTN_W) {
                new_hover = i;
                break;
            }
        }
    }

    if (new_hover != g_hovered_btn) {
        int old = g_hovered_btn;
        g_hovered_btn = new_hover;
        if (old >= 0)      draw_btn(old, 0);
        if (new_hover >= 0) draw_btn(new_hover, 1);
    }
}

/* ── Click handler ───────────────────────────────────────────────────────── */
/*
 * Called from the main event loop (not directly from IRQ).
 * Checks taskbar buttons only — WM click (drag/close) is handled
 * separately via wm_handle_click().
 */
static void handle_taskbar_click(int mx, int my) {
    int ty = g_sh - TASKBAR_H;
    if (my < ty || my >= ty + TASKBAR_H) return;

    for (int i = 0; i < BTN_COUNT; i++) {
        if (mx >= g_btns[i].x && mx < g_btns[i].x + BTN_W) {
            switch (i) {
                case 0: /* logo — no action */ break;
                case 1: app_open_terminal();    break;
                case 2: app_open_filemanager(); break;
                case 3: app_open_texteditor();  break;
                case 4: app_open_sysinfo();     break;
                case 5: app_open_partmgr();     break;
            }
            return;
        }
    }
}

/* ── fb_char_hook ─────────────────────────────────────────────────────────── */
static void desktop_fb_hook(char c) {
    term_putc(c);
}

/* ── Main event loop ─────────────────────────────────────────────────────── */
/*
 * This replaces the old kshell_run() at the end of desktop_start().
 *
 * Each iteration:
 *  1. Drain the mouse delta — wm_handle_move updates drag state and cursor.
 *  2. Check for a pending click — wm_handle_click handles WM chrome first,
 *     then we handle the taskbar.
 *  3. Feed one character to the kshell (non-blocking kbd_poll).
 *  4. sched_yield() so other threads (personalities) keep running.
 *
 * Because we never block in hlt, the cursor moves smoothly and windows
 * respond to dragging even while the shell is "waiting" for input.
 */
static void desktop_event_loop(void) {
    /* Snapshot of last known mouse state */
    int last_mx = mouse_get_x();
    int last_my = mouse_get_y();
    uint8_t last_btn = (uint8_t)mouse_get_buttons();

    for (;;) {
        int mx      = mouse_get_x();
        int my      = mouse_get_y();
        uint8_t btn = (uint8_t)mouse_get_buttons();

        /* ── Mouse move ── */
        if (mx != last_mx || my != last_my || btn != last_btn) {
            wm_handle_move(mx, my, btn);
            update_taskbar_hover(mx, my);
            last_mx  = mx;
            last_my  = my;
            last_btn = btn;
        }

        /* ── Mouse click (left button falling edge: was 0, now 1) ── */
        /* We detect the press here rather than relying solely on the
         * IRQ callback so the taskbar and WM share the same code path. */
        static uint8_t prev_btn = 0;
        if ((btn & 1) && !(prev_btn & 1)) {
            /* WM handles title-bar drag start and close button */
            wm_handle_click(mx, my, btn);
            /* Taskbar buttons */
            handle_taskbar_click(mx, my);
        }
        if ((btn & 2) && !(prev_btn & 2)) {
            wm_handle_click(mx, my, 2);
        }
        prev_btn = btn;

        /* ── Keyboard routing ── */
        int c = kbd_poll();
        if (c != -1) {
            /* wm.h has no focus/on_key system — feed all keyboard input
             * directly to the kshell. To add per-window keyboard routing,
             * add on_key + focused tracking to wm_window_t first. */
            kshell_feed((char)c);
        }

        /* ── New taskbar tick: drives clock auto-advance + popup animations ── */
        taskbar_tick();
        taskbar_handle_mouse(mx, my, btn);

        /* ── Compositor: blend dirty surfaces → framebuffer ── */
        compositor_flush();

        /* ── Yield to other kernel threads / personalities ── */
        sched_yield();
    }
}

/* ── Entry point ─────────────────────────────────────────────────────────── */
void desktop_start(void) {
    g_sw = (int)fb_get_width();
    g_sh = (int)fb_get_height();

    serial_puts("[Desktop] Starting desktop environment.\n");

    /* Draw background, dot grid, taskbar */
    draw_desktop_bg();
    draw_watermark();
    draw_taskbar();

    /* Cursor is now on top of the fully-painted desktop */
    gfx_cursor_show();

    /* Open the built-in terminal window */
    term_init(20, 20);

    /* Route all fb_putc output to the terminal widget */
    fb_set_char_hook(desktop_fb_hook);
    fb_set_silent(0);

    /* Initialise the kshell state machine (prints banner, sets up prompt) */
    kshell_init();

    serial_puts("[Desktop] Entering event loop.\n");

    /* Non-blocking event loop — never calls hlt, never blocks. */
    desktop_event_loop();
}