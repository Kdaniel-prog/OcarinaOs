#include "desktop.h"
#include "terminal.h"
#include "fb.h"            /* -Ihal   */
#include "gfx.h"
#include "serial.h"
#include "wm/wm.h"         /* -Ikernel */
#include "shell/kshell.h"
#include "version.h"
#include "version.h"
#include <stdint.h>

/* ── Palette ─────────────────────────────────────────────────────────── */
#define DESK_BG      0x0A1628   /* dark navy                           */
#define DESK_DOT     0x0F1E38   /* subtle grid dot                     */
#define TASK_BG      0x101828   /* taskbar background                  */
#define TASK_BORDER  0x243860   /* taskbar top border                  */
#define TASK_LOGO_BG 0x1A2D50   /* logo button background              */
#define TASK_H       28         /* taskbar height in pixels            */
#define LOGO_W       124        /* width of the logo button            */

/* ── Desktop background ──────────────────────────────────────────────── */

static void draw_background(int sw, int sh) {
    /* Solid dark background */
    gfx_fill_rect(0, 0, sw, sh - TASK_H, DESK_BG);

    /* Subtle dot-grid overlay */
    uint32_t *fb = (uint32_t *)fb_get_base();
    uint64_t pitch4 = fb_get_pitch() / 4;
    for (int y = 16; y < sh - TASK_H; y += 28)
        for (int x = 16; x < sw; x += 28)
            fb[y * pitch4 + x] = DESK_DOT;

    /* Watermark: bottom-right of desktop area */
    fb_draw_str_at(sw - 82, sh - TASK_H - 16,
                   OS_NAME, 0x152030, DESK_BG);
}

/* ── Taskbar ─────────────────────────────────────────────────────────── */

static void draw_taskbar(int sw, int sh) {
    int ty = sh - TASK_H;

    /* Background */
    gfx_fill_rect(0, ty, sw, TASK_H, TASK_BG);
    /* Top separator line */
    gfx_hline(0, ty, sw, TASK_BORDER);

    /* Logo / start button */
    gfx_fill_rect(0, ty, LOGO_W, TASK_H, TASK_LOGO_BG);
    gfx_draw_rect(0, ty, LOGO_W, TASK_H, TASK_BORDER);
    fb_draw_str_at(8, ty + (TASK_H - 8) / 2, OS_NAME_VER, 0x00D4FF, TASK_LOGO_BG);

    /* Right-side label */
    fb_draw_str_at(sw - 84, ty + (TASK_H - 8) / 2,
                   "x86_64  Ring-0", 0x2A3E60, TASK_BG);
}

/* ── Entry point ─────────────────────────────────────────────────────── */

void desktop_start(void) {
    int sw = (int)fb_get_width();
    int sh = (int)fb_get_height();

    draw_background(sw, sh);
    draw_taskbar(sw, sh);

    /* Open the terminal window horizontally centred, near the top */
    int tx = (sw - TERM_WIN_W) / 2;
    if (tx < 20) tx = 20;
    term_init(tx, 30);

    /* Redirect all fb_putc / fb_set_color output to the terminal */
    fb_set_char_hook (term_putc);
    fb_set_color_hook(term_color);

    serial_puts("[Desktop] Desktop ready. Launching kshell in terminal.\n");

    /* kshell_run() blocks forever — this is intentional */
    kshell_run();
}
