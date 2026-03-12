#include "desktop.h"
#include "terminal.h"
#include "../wm/wm.h"
#include "../../hal/fb.h"
#include "../../hal/gfx.h"
#include "../../hal/serial.h"
#include "../../hal/mouse.h"
#include "../../kernel/shell/kshell.h"
#include "version.h"
#include <stdint.h>

/* ── Palette ─────────────────────────────────────────────────────────────── */
#define DESK_BG_TOP  0x080F1C
#define DESK_BG_BOT  0x0D1A30
#define DESK_DOT     0x0D1E36
#define TASK_BG      0x080F1C
#define TASK_BORDER  0x1A2D50
#define TASK_H       32
#define LOGO_BG      0x0E1E38
#define LOGO_W       80
#define LOGO_ACCENT  0x0078D4

/* ── Helpers ─────────────────────────────────────────────────────────────── */
static int str_len(const char *s) { int n = 0; while (s[n]) n++; return n; }

/* ── Desktop background ──────────────────────────────────────────────────── */
static void draw_background(int sw, int sh) {
    uint8_t  *base   = fb_get_base();
    uint64_t  pitch  = fb_get_pitch();
    int       desk_h = sh - TASK_H;

    int r0 = (DESK_BG_TOP >> 16) & 0xFF, g0 = (DESK_BG_TOP >> 8) & 0xFF, b0 = DESK_BG_TOP & 0xFF;
    int r1 = (DESK_BG_BOT >> 16) & 0xFF, g1 = (DESK_BG_BOT >> 8) & 0xFF, b1 = DESK_BG_BOT & 0xFF;

    for (int y = 0; y < desk_h; y++) {
        uint32_t col = (uint32_t)(
            ((r0 + (r1 - r0) * y / desk_h) << 16) |
            ((g0 + (g1 - g0) * y / desk_h) <<  8) |
             (b0 + (b1 - b0) * y / desk_h));
        uint32_t *row = (uint32_t *)(base + (uint64_t)y * pitch);
        for (int x = 0; x < sw; x++) row[x] = col;
    }

    for (int y = 20; y < desk_h; y += 28)
        for (int x = 20; x < sw; x += 28)
            ((uint32_t *)(base + (uint64_t)y * pitch))[x] = DESK_DOT;
}

/* ── Taskbar ─────────────────────────────────────────────────────────────── */
static void draw_taskbar(int sw, int sh) {
    int ty = sh - TASK_H;

    gfx_fill_rect(0, ty, sw, TASK_H, TASK_BG);
    gfx_hline(0, ty,     sw, TASK_BORDER);
    gfx_hline(0, ty + 1, sw, 0x0F1E3A);

    /* Logo button */
    gfx_fill_rect(0, ty, LOGO_W, TASK_H, LOGO_BG);
    gfx_fill_rect(0, ty + 1, 2, TASK_H - 1, LOGO_ACCENT);
    const char *name  = OS_NAME;
    int name_w = str_len(name) * 9;
    int name_x = LOGO_W / 2 - name_w / 2 + 2;
    fb_draw_str_at(name_x, ty + (TASK_H - 8) / 2, name, 0x00D4FF, LOGO_BG);
    gfx_fill_rect(LOGO_W, ty + 4, 1, TASK_H - 8, 0x1A2D50);

    /* Right info — only draw if they fit */
    const char *arch = "x86_64";
    const char *ver  = OS_VERSION_STR;
    int arch_w = str_len(arch) * 9;
    int ver_w  = str_len(ver)  * 9;
    int arch_x = sw - arch_w - 12;
    int ver_x  = arch_x - ver_w - 16;

    if (arch_x > LOGO_W + 8)
        fb_draw_str_at(arch_x, ty + (TASK_H - 8) / 2, arch, 0x1E3A5A, TASK_BG);
    if (ver_x > LOGO_W + 8)
        fb_draw_str_at(ver_x,  ty + (TASK_H - 8) / 2, ver,  0x162840, TASK_BG);
}

/* ── Entry point ─────────────────────────────────────────────────────────── */
void desktop_start(void) {
    int sw = (int)fb_get_width();
    int sh = (int)fb_get_height();

    wm_init();
    draw_background(sw, sh);
    draw_taskbar(sw, sh);

    /* Centre terminal horizontally, clamp to screen bounds */
    int tx = (sw - TERM_WIN_W) / 2;
    if (tx < 8) tx = 8;
    if (tx + TERM_WIN_W > sw - 8) tx = sw - TERM_WIN_W - 8;
    if (tx < 8) tx = 8;

    /* Vertically: near top, but leave gap for title bar */
    int ty_win = 24;
    /* Clamp bottom: must fit above taskbar */
    int max_ty = sh - TASK_H - TERM_WIN_H - 4;
    if (ty_win > max_ty) ty_win = max_ty;
    if (ty_win < 4)      ty_win = 4;

    term_init(tx, ty_win);

    fb_set_char_hook (term_putc);
    fb_set_color_hook(term_color);

    serial_puts("[Desktop] Desktop ready. Launching kshell in terminal.\n");
    kshell_run();
}