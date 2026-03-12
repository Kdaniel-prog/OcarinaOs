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

/* ── Palette ──────────────────────────────────────────────────────────────── */
#define COL_BG          0x000000   /* pure black                               */
#define COL_TITLE       0x00D4FF   /* cyan – main OS name                      */
#define COL_TITLE_DIM   0x005577   /* darker cyan – shadow / second pass       */
#define COL_TAGLINE     0x2A3A4A   /* dark slate – tagline                     */
#define COL_BAR_BG      0x0A0F18   /* almost-black – progress track            */
#define COL_BAR_EDGE    0x112233   /* subtle border                            */
#define COL_BAR_LO      0x0055AA   /* bar gradient – left (deep blue)          */
#define COL_BAR_HI      0x00D4FF   /* bar gradient – right (cyan)              */
#define COL_BAR_SHINE   0x88EEFF   /* top-edge highlight on bar                */
#define COL_PCT         0x1A3A55   /* percentage text                          */
#define COL_F2          0x141E28   /* F2 hint – barely visible                 */
#define COL_DOT         0x0A1520   /* background dot grid                      */

/* ── Helpers ──────────────────────────────────────────────────────────────── */

static inline uint32_t lerp_col(uint32_t a, uint32_t b, int t, int max) {
    if (max <= 0) return b;
    int ra = (a >> 16) & 0xFF, ga = (a >> 8) & 0xFF, ba = a & 0xFF;
    int rb = (b >> 16) & 0xFF, gb = (b >> 8) & 0xFF, bb = b & 0xFF;
    return (uint32_t)(((ra + (rb - ra) * t / max) << 16) |
                      ((ga + (gb - ga) * t / max) <<  8) |
                       (ba + (bb - ba) * t / max));
}


/* ── Proper scaled text renderer ──────────────────────────────────────────── *
 * We can't access the font table directly from here, so we use a trick:       *
 * render the char at 1× into a tiny off-screen scratch area of the            *
 * framebuffer (bottom-right corner, guaranteed off-screen for any sane res),  *
 * then read the pixels back and up-scale.                                      *
 * ─────────────────────────────────────────────────────────────────────────── */
static void draw_char_scaled(int x, int y, char c,
                              uint32_t fg, uint32_t bg, int scale) {
    uint64_t sw = fb_get_width();
    uint64_t sh = fb_get_height();
    uint64_t pitch = fb_get_pitch();
    uint8_t *base  = fb_get_base();

    /* Scratch area: top-left corner of framebuffer, hidden under BG later */
    int sx0 = 0, sy0 = 0;
    fb_draw_char_at(sx0, sy0, c, fg, bg);

    /* Read each pixel of the 8×8 glyph and splat scale×scale blocks */
    for (int row = 0; row < 8 && (uint64_t)(y + row * scale) < sh; row++) {
        for (int col = 0; col < 8 && (uint64_t)(x + col * scale) < sw; col++) {
            uint32_t px = ((uint32_t *)(base + (uint64_t)(sy0 + row) * pitch))[sx0 + col];
            for (int dy = 0; dy < scale; dy++)
                for (int dx = 0; dx < scale; dx++) {
                    int fx = x + col * scale + dx;
                    int fy = y + row * scale + dy;
                    if ((uint64_t)fx < sw && (uint64_t)fy < sh)
                        ((uint32_t *)(base + (uint64_t)fy * pitch))[fx] = px;
                }
        }
    }

    /* Erase scratch area */
    for (int row = 0; row < 8; row++)
        for (int col = 0; col < 8; col++)
            ((uint32_t *)(base + (uint64_t)(sy0 + row) * pitch))[sx0 + col] = COL_BG;
}

static void draw_str_scaled_v2(int x, int y, const char *s,
                                uint32_t fg, uint32_t bg, int scale) {
    for (; *s; s++) {
        draw_char_scaled(x, y, *s, fg, bg, scale);
        x += 8 * scale + scale; /* glyph width + 1 gap, both scaled */
    }
}

/* ── Utility: string length ───────────────────────────────────────────────── */
static int slen(const char *s) { int n = 0; while (s[n]) n++; return n; }

/* ── Utility: integer to decimal string, returns length ──────────────────── */
static int itodec(int v, char *buf) {
    if (v == 0) { buf[0] = '0'; buf[1] = '\0'; return 1; }
    int i = 0; char tmp[12];
    while (v > 0) { tmp[i++] = '0' + v % 10; v /= 10; }
    int len = i;
    for (int j = 0; j < len; j++) buf[j] = tmp[len - 1 - j];
    buf[len] = '\0';
    return len;
}

/* ── Dot-grid background ──────────────────────────────────────────────────── */
static void draw_dotgrid(int sw, int sh) {
    for (int y = 0; y < sh; y += 28)
        for (int x = 0; x < sw; x += 28)
            gfx_fill_rect(x, y, 1, 1, COL_DOT);
}

/* ── Progress bar ─────────────────────────────────────────────────────────── *
 *  Draws a horizontal pill-shaped progress bar, filled to `pct` (0-100).     *
 *  bx, by = top-left of outer track; bw, bh = track dimensions.              *
 * ─────────────────────────────────────────────────────────────────────────── */
static void draw_progress_bar(int bx, int by, int bw, int bh, int pct) {
    /* Track background */
    gfx_fill_rect(bx, by, bw, bh, COL_BAR_BG);
    /* Track border */
    gfx_draw_rect(bx, by, bw, bh, COL_BAR_EDGE);

    if (pct <= 0) return;

    /* Inner fill region (1px inset from border) */
    int inner_x = bx + 1;
    int inner_y = by + 1;
    int inner_h = bh - 2;
    int inner_w = (bw - 2) * pct / 100;
    if (inner_w < 1) inner_w = 1;

    /* Horizontal gradient: draw column by column */
    for (int i = 0; i < inner_w; i++) {
        uint32_t col = lerp_col(COL_BAR_LO, COL_BAR_HI, i, inner_w - 1);
        gfx_fill_rect(inner_x + i, inner_y, 1, inner_h, col);
    }

    /* Top-edge shine: 1px bright line on the upper half of the fill */
    for (int i = 0; i < inner_w; i++) {
        uint32_t shine = lerp_col(COL_BAR_LO, COL_BAR_SHINE, i, inner_w - 1);
        ((uint32_t *)(fb_get_base() +
            (uint64_t)(inner_y) * fb_get_pitch()))[inner_x + i] = shine;
    }

    /* Bright right-edge cap */
    if (inner_w > 0)
        gfx_fill_rect(inner_x + inner_w - 1, inner_y, 1, inner_h, COL_BAR_HI);
}

/* ── Percentage text next to bar ──────────────────────────────────────────── */
static void draw_pct_text(int bar_x, int bar_y, int bar_w, int bar_h, int pct) {
    /* Erase previous text area */
    int tx = bar_x + bar_w + 10;
    int ty = bar_y + (bar_h - 8) / 2;
    gfx_fill_rect(tx, ty - 1, 36, 10, COL_BG);

    char buf[8];
    int  len = itodec(pct, buf);
    buf[len] = '%'; buf[len + 1] = '\0';
    fb_draw_str_at(tx, ty, buf, COL_PCT, COL_BG);
}

/* ── Static splash elements (drawn once) ─────────────────────────────────── */
static int g_sw, g_sh;

/* Layout constants – computed in draw_splash_static, used in update */
static int g_bar_x, g_bar_y, g_bar_w, g_bar_h;

static void draw_splash_static(void) {
    g_sw = (int)fb_get_width();
    g_sh = (int)fb_get_height();

    /* Full black fill */
    gfx_fill_rect(0, 0, g_sw, g_sh, COL_BG);

    /* Subtle dot grid */
    draw_dotgrid(g_sw, g_sh);

    /* ── Title: "OcarinaOs" scaled 3× ── */
    const char *title = OS_NAME;
    int scale  = 3;
    int cw     = 8 * scale + scale;          /* 25px per char at scale 3 */
    int title_w = slen(title) * cw - scale;  /* total pixel width        */
    int title_h = 8 * scale;                 /* 24px tall                */
    int title_x = (g_sw - title_w) / 2;
    int title_y = g_sh / 2 - title_h - 32;  /* slightly above centre    */

    /* Shadow pass (offset 2px down-right, dimmer cyan) */
    draw_str_scaled_v2(title_x + 2, title_y + 2, title, COL_TITLE_DIM, COL_BG, scale);
    /* Main pass */
    draw_str_scaled_v2(title_x, title_y, title, COL_TITLE, COL_BG, scale);

    /* ── Tagline ── */
    const char *tagline = OS_TAGLINE;
    int tag_w = slen(tagline) * 9;   /* FB_CHAR_W = 9 */
    int tag_x = (g_sw - tag_w) / 2;
    int tag_y = title_y + title_h + 10;
    fb_draw_str_at(tag_x, tag_y, tagline, COL_TAGLINE, COL_BG);

    /* ── Progress bar geometry ── */
    g_bar_w = 320;
    g_bar_h = 6;
    g_bar_x = (g_sw - g_bar_w) / 2;
    g_bar_y = tag_y + 28;

    /* Draw empty track */
    draw_progress_bar(g_bar_x, g_bar_y, g_bar_w, g_bar_h, 0);

    /* ── F2 hint ── */
    const char *hint = "Press F2 for firmware setup";
    int hint_w = slen(hint) * 9;
    fb_draw_str_at((g_sw - hint_w) / 2, g_sh - 24, hint, COL_F2, COL_BG);
}

/* ── Incremental update (called each % tick) ──────────────────────────────── */
static void update_splash(int pct) {
    draw_progress_bar(g_bar_x, g_bar_y, g_bar_w, g_bar_h, pct);
    draw_pct_text(g_bar_x, g_bar_y, g_bar_w, g_bar_h, pct);
}

/* ── Boot entry point ─────────────────────────────────────────────────────── */
void boot_flow_run(void) {
    /* Wait for first PIT tick with spin fallback */
    uint64_t wspin = 0;
    while (tick_count == 0 && wspin < 5000000ULL) {
        wspin++;
        __asm__ volatile("pause");
    }

    draw_splash_static();
    update_splash(0);

    /* Cache screen dimensions for the loop */
    uint64_t start      = tick_count;
    uint64_t dur        = 200;           /* 2 s at 100 Hz */
    uint64_t last_pct   = 101;
    uint64_t spin_count = 0;
    uint64_t spin_dur   = 80000000ULL;   /* ~2 s spin fallback */

    while (1) {
        uint64_t tp = (tick_count - start >= dur) ? 100
                    : (tick_count - start) * 100 / dur;
        uint64_t sp = (spin_count >= spin_dur) ? 100
                    : spin_count * 100 / spin_dur;
        uint64_t pct = (tp > sp) ? tp : sp;

        /* F2 → firmware setup */
        int k = kbd_poll();
        if (k == KBD_KEY_F2) {
            serial_puts("[Boot] F2 – entering firmware setup.\n");
            firmware_enter_setup();
        }

        if (pct != last_pct) {
            update_splash((int)pct);
            last_pct = pct;
        }

        if (pct >= 100) break;

        spin_count++;
        __asm__ volatile("pause");
    }

    update_splash(100);
    serial_puts("[Boot] Splash done. Starting desktop.\n");
    desktop_start();
}