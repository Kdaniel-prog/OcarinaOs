#include "boot_flow.h"
#include "version.h"
#include "fb.h"
#include "gfx.h"
#include "serial.h"
#include "kbd.h"
#include "firmware.h"
#include "desktop/desktop.h"
#include <stdint.h>

extern volatile uint64_t tick_count;

/* ── Screen layout constants ─────────────────────────────────────────────── */
static int g_sw, g_sh;          /* screen dimensions, cached after first call */

/* ── Integer helpers ─────────────────────────────────────────────────────── */
static int lerp_col(uint32_t a, uint32_t b, int t, int max) {
    /* Linearly interpolate two RGB colours, t in [0, max] */
    int ra = (a >> 16) & 0xFF, ga = (a >> 8) & 0xFF, ba = a & 0xFF;
    int rb = (b >> 16) & 0xFF, gb = (b >> 8) & 0xFF, bb = b & 0xFF;
    int r = ra + (rb - ra) * t / max;
    int g = ga + (gb - ga) * t / max;
    int bl = ba + (bb - ba) * t / max;
    return (r << 16) | (g << 8) | bl;
}

/* ── Ocarina icon ─────────────────────────────────────────────────────────── *
 *  cx, cy = centre of icon body                                               *
 *  sz     = body half-height (body width = sz * 5/2)                          *
 *  pct    = fill percentage 0-100 (0 = outline only, 100 = full)              *
 * ─────────────────────────────────────────────────────────────────────────── */
static void draw_ocarina_icon(int cx, int cy, int sz, int pct) {
    int rx = sz * 5 / 2;   /* body half-width  */
    int ry = sz;            /* body half-height */
    uint32_t panel_bg = 0x060D18;

    /* 1. Clear area (body bounding box + margins) */
    gfx_fill_rect(cx - rx - 10, cy - ry - 10,
                  rx * 2 + 30 + sz / 2, ry * 2 + 20, panel_bg);

    /* 2. Outer glow ring (concentric outlines, dark to bright) */
    for (int i = 4; i >= 1; i--) {
        uint32_t gc = (uint32_t)(0x001A2E + i * 0x001020);
        gfx_draw_ellipse(cx, cy, rx + i * 2, ry + i * 2, gc);
    }

    /* 3. Body — filled up to fill_y, then outline only */
    int fill_y = cy + ry - (ry * 2 * pct / 100);  /* Y where fill starts from bottom */

    /* Outline (always visible) */
    gfx_draw_ellipse(cx, cy, rx, ry, 0x00D4FF);

    /* Fill region: bottom portion (from fill_y to cy+ry) */
    if (pct > 0) {
        /* Gradient: bottom (dark blue) to top (bright cyan) */
        for (int y = cy + ry; y >= fill_y && y >= cy - ry; y--) {
            int t = (cy + ry) - y;           /* 0 at bottom, increases upward */
            int range = cy + ry - fill_y + 1;
            uint32_t col = (range > 0)
                ? (uint32_t)lerp_col(0x0044AA, 0x00D4FF, t, range)
                : 0x00D4FF;
            /* Recompute xspan for this y */
            int dy = y - cy;
            int64_t rx2 = (int64_t)rx * rx;
            int64_t ry2 = (int64_t)ry * ry;
            int64_t val = rx2 * (ry2 - (int64_t)dy * dy);
            if (val < 0) continue;
            /* integer sqrt */
            int64_t xs = val / ry2;
            int64_t xsr = 0, tmp = xs;
            if (tmp > 0) {
                xsr = tmp;
                int64_t yy = (xsr + 1)/2;
                while (yy < xsr) { xsr = yy; yy = (xsr + tmp/xsr)/2; }
            }
            gfx_hline(cx - (int)xsr, y, (int)xsr * 2 + 1, col);
        }
        /* Redraw outline on top of fill */
        gfx_draw_ellipse(cx, cy, rx, ry, 0x00D4FF);
    }

    /* 4. Highlight (top-left gloss spot) — only visible when filled past that area */
    if (pct > 60) {
        gfx_fill_ellipse(cx - rx / 3, cy - ry / 2, rx / 6, ry / 5,
                         (uint32_t)lerp_col(0x00D4FF, 0xC0F4FF, pct - 60, 40));
    }

    /* 5. Mouthpiece (right protrusion) */
    {
        int mx = cx + rx;
        int mw = sz / 2 + 4;
        int mh = sz / 3;
        gfx_fill_rect(mx, cy - mh / 2, mw, mh, 0x0088AA);
        gfx_fill_rect(mx + mw, cy - mh / 3, mw / 2, mh * 2 / 3, 0x005577);
        gfx_draw_rect(mx, cy - mh / 2, mw, mh, 0x00D4FF);
    }

    /* 6. Finger holes (dark circles, always on top) */
    {
        int hr = sz / 7 + 1;  /* hole radius */
        /* Top row: 3 holes */
        gfx_fill_ellipse(cx - rx / 2, cy - ry / 3, hr, hr, 0x000A14);
        gfx_fill_ellipse(cx,           cy - ry / 2, hr, hr, 0x000A14);
        gfx_fill_ellipse(cx + rx / 2,  cy - ry / 3, hr, hr, 0x000A14);
        /* Bottom row: 2 holes */
        gfx_fill_ellipse(cx - rx / 4,  cy + ry / 3, hr - 1, hr - 1, 0x000A14);
        gfx_fill_ellipse(cx + rx / 4,  cy + ry / 3, hr - 1, hr - 1, 0x000A14);
        /* Hole rings (subtle cyan border) */
        gfx_draw_ellipse(cx - rx / 2, cy - ry / 3, hr, hr, 0x003355);
        gfx_draw_ellipse(cx,           cy - ry / 2, hr, hr, 0x003355);
        gfx_draw_ellipse(cx + rx / 2,  cy - ry / 3, hr, hr, 0x003355);
        gfx_draw_ellipse(cx - rx / 4,  cy + ry / 3, hr - 1, hr - 1, 0x003355);
        gfx_draw_ellipse(cx + rx / 4,  cy + ry / 3, hr - 1, hr - 1, 0x003355);
    }

    /* 7. Percentage text (centered below icon) */
    {
        char pct_str[8];
        int  pp = pct;
        int  pi = 0;
        if (pp == 0) { pct_str[pi++] = '0'; }
        else {
            if (pp >= 100) { pct_str[pi++] = '1'; pct_str[pi++] = '0'; pct_str[pi++] = '0'; }
            else if (pp >= 10) { pct_str[pi++] = '0' + pp / 10; pct_str[pi++] = '0' + pp % 10; }
            else { pct_str[pi++] = '0' + pp; }
        }
        pct_str[pi++] = '%'; pct_str[pi] = '\0';
        /* Center the string (each char is 9px wide) */
        int tx = cx - (pi * 9) / 2;
        fb_draw_str_at(tx, cy + ry + 14, pct_str, 0x446677, panel_bg);
    }
}

/* ── Splash draw (called once) ────────────────────────────────────────────── */
static void draw_splash(void) {
    g_sw = (int)fb_get_width();
    g_sh = (int)fb_get_height();

    /* Full black background */
    gfx_fill_rect(0, 0, g_sw, g_sh, 0x000000);

    /* Dark panel */
    int pw = 480, ph = g_sh > 400 ? 320 : 280;
    int px = (g_sw - pw) / 2;
    int py = (g_sh - ph) / 2;
    gfx_fill_rect(px, py, pw, ph, 0x060D18);
    gfx_draw_rect(px, py, pw, ph, 0x00D4FF);
    gfx_draw_rect(px + 2, py + 2, pw - 4, ph - 4, 0x0A1830);

    /* Rainbow stripe across top */
    static const uint32_t bars[] = {
        0xFF4444, 0xFF8800, 0xFFCC00, 0x33CC55,
        0x00D4FF, 0x4488FF, 0x9944FF, 0xFF44AA
    };
    int bw = pw / 8;
    for (int i = 0; i < 8; i++)
        gfx_fill_rect(px + i * bw, py, bw, 4, bars[i]);

    /* OS name */
    int ty = py + 14;
    int tx = px + (pw - 9 * 9) / 2;
    fb_draw_str_at(tx,   ty,   OS_NAME, 0x00D4FF, 0x060D18);
    fb_draw_str_at(tx+1, ty,   OS_NAME, 0x00D4FF, 0x060D18);
    fb_draw_str_at(tx,   ty+1, OS_NAME, 0x004880, 0x060D18);

    /* Tagline */
    fb_draw_str_at(px + 14, ty + 16, OS_FULL_BANNER, 0x445566, 0x060D18);

    /* Personality labels */
    fb_draw_str_at(px + 70,       ty + 32, "Linux",   0xFF9900, 0x060D18);
    fb_draw_str_at(px + 70 + 54,  ty + 32, "*",       0x334455, 0x060D18);
    fb_draw_str_at(px + 70 + 72,  ty + 32, "Windows", 0x00B0F0, 0x060D18);
    fb_draw_str_at(px + 70 + 144, ty + 32, "*",       0x334455, 0x060D18);
    fb_draw_str_at(px + 70 + 162, ty + 32, "macOS",   0xAAAAAA, 0x060D18);

    /* Separator line */
    gfx_hline(px + 10, ty + 50, pw - 20, 0x0A1830);

    /* F2 hint */
    fb_draw_str_at(px + 14, py + ph - 18,
        "Press F2 to enter firmware setup", 0x1A3855, 0x060D18);

    /* Initial (empty) icon -- centred in the lower area of the panel */
    int icon_cx = px + pw / 2;
    int icon_cy = py + 80 + (ph - 80) / 2 - 20;
    draw_ocarina_icon(icon_cx, icon_cy, 28, 0);
}

/* ── Boot entry point ─────────────────────────────────────────────────────── */
void boot_flow_run(void) {
    /* Wait for first PIT tick -- with spin fallback if PIT not firing */
    uint64_t wspin = 0;
    while (tick_count == 0 && wspin < 5000000ULL) {
        wspin++;
        __asm__ volatile("pause");
    }

    draw_splash();

    /* Cached icon centre for updates */
    int sw = (int)fb_get_width();
    int sh = (int)fb_get_height();
    int pw = 480, ph = sh > 400 ? 320 : 280;
    int px = (sw - pw) / 2;
    int py = (sh - ph) / 2;
    int icon_cx = px + pw / 2;
    int icon_cy = py + 80 + (ph - 80) / 2 - 20;

    uint64_t start       = tick_count;
    uint64_t dur         = 200;   /* 2 s at 100 Hz */
    uint64_t last_pct    = 101;
    uint64_t spin_count  = 0;
    uint64_t spin_dur    = 80000000ULL;  /* ~2 s spin fallback */

    while (1) {
        /* Compute progress -- tick-based or spin-based, whichever is larger */
        uint64_t tp = (tick_count - start >= dur) ? 100 : (tick_count - start) * 100 / dur;
        uint64_t sp = (spin_count >= spin_dur) ? 100 : spin_count * 100 / spin_dur;
        uint64_t pct = (tp > sp) ? tp : sp;

        /* F2 firmware entry */
        int k = kbd_poll();
        if (k == KBD_KEY_F2) {
            serial_puts("[Boot] F2 - entering firmware setup.\n");
            firmware_enter_setup();
        }

        if (pct != last_pct) {
            draw_ocarina_icon(icon_cx, icon_cy, 28, (int)pct);
            last_pct = pct;
        }

        if (pct >= 100) break;

        spin_count++;
        __asm__ volatile("pause");
    }

    draw_ocarina_icon(icon_cx, icon_cy, 28, 100);
    serial_puts("[Boot] Splash done. Starting desktop.\n");
    desktop_start();
}
