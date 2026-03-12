/*
 * desktop.c — OcarinaOs  (Phase 13)
 */

#include "desktop.h"
#include "terminal.h"
#include "apps.h"
#include "fb.h"
#include "gfx.h"
#include "serial.h"
#include "mouse.h"
#include "wm/wm.h"
#include "shell/kshell.h"
#include <stdint.h>

#define COL_DESKTOP_BG   0x0D1117
#define COL_DOT          0x111922
#define COL_TASKBAR_BG   0x090D12
#define COL_TASKBAR_LINE 0x1A2A3A
#define COL_BTN_BG       0x0F1923
#define COL_BTN_FG       0x7AADCC
#define COL_LOGO_FG      0x00D4FF
#define COL_WATERMARK    0x111922

#define TASKBAR_H  28
#define BTN_W      88
#define BTN_H      20
#define BTN_PAD_Y   4

static int g_sw = 0;
static int g_sh = 0;

typedef struct { const char *label; int x; } btn_t;
#define BTN_COUNT 5
static btn_t g_btns[BTN_COUNT] = {
    { "OcarinaOs", 0 },
    { "Terminal",  0 },
    { "Files",     0 },
    { "Editor",    0 },
    { "SysInfo",   0 },
};

static int dt_slen(const char *s) { int n=0; while(s[n]) n++; return n; }

static void draw_dotgrid(void) {
    for (int y = 0; y < g_sh - TASKBAR_H; y += 24)
        for (int x = 0; x < g_sw; x += 24)
            gfx_fill_rect(x, y, 1, 1, COL_DOT);
}

static void draw_watermark(void) {
    const char *wm = "OcarinaOs";
    int wx = g_sw - dt_slen(wm) * 9 - 10;
    int wy = g_sh - TASKBAR_H - 14;
    fb_draw_str_at(wx, wy, wm, COL_WATERMARK, COL_DESKTOP_BG);
}

static void draw_taskbar(void) {
    int ty = g_sh - TASKBAR_H;
    gfx_fill_rect(0, ty, g_sw, TASKBAR_H, COL_TASKBAR_BG);
    gfx_fill_rect(0, ty, g_sw, 1,         COL_TASKBAR_LINE);

    int bx = 4;
    for (int i = 0; i < BTN_COUNT; i++) {
        g_btns[i].x  = bx;
        uint32_t bg  = (i == 0) ? 0x001830 : COL_BTN_BG;
        uint32_t fg  = (i == 0) ? COL_LOGO_FG : COL_BTN_FG;

        gfx_fill_rect(bx, ty + BTN_PAD_Y, BTN_W, BTN_H, bg);
        gfx_draw_rect(bx, ty + BTN_PAD_Y, BTN_W, BTN_H, COL_TASKBAR_LINE);

        int lw = dt_slen(g_btns[i].label) * 9;
        int lx = bx + (BTN_W - lw) / 2;
        int ly = ty + BTN_PAD_Y + (BTN_H - 8) / 2;
        fb_draw_str_at(lx, ly, g_btns[i].label, fg, bg);

        bx += BTN_W + 4;
    }
}

static void desktop_on_click(int mx, int my, uint8_t btn) {
    if (!(btn & 1)) return;
    int ty = g_sh - TASKBAR_H;
    if (my < ty || my >= ty + TASKBAR_H) return;

    for (int i = 0; i < BTN_COUNT; i++) {
        if (mx >= g_btns[i].x && mx < g_btns[i].x + BTN_W) {
            switch (i) {
                case 0: break;
                case 1: app_open_terminal();    break;
                case 2: app_open_filemanager(); break;
                case 3: app_open_texteditor();  break;
                case 4: app_open_sysinfo();     break;
            }
            return;
        }
    }
}

static void desktop_fb_hook(char c) {
    term_putc(c);
}

void desktop_start(void) {
    g_sw = (int)fb_get_width();
    g_sh = (int)fb_get_height();

    serial_puts("[Desktop] Starting desktop.\n");

    gfx_fill_rect(0, 0, g_sw, g_sh, COL_DESKTOP_BG);
    draw_dotgrid();
    draw_watermark();
    draw_taskbar();

    term_init(20, 20);

    fb_set_char_hook(desktop_fb_hook);
    fb_set_silent(0);

    mouse_set_click_cb(desktop_on_click);

    serial_puts("[Desktop] Launching kshell.\n");

    kshell_run();
}