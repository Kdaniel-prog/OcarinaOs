#include "boot_flow.h"
#include "fb.h"               /* -Ihal */
#include "gfx.h"
#include "serial.h"
#include "kbd.h"
#include "firmware.h"
#include "desktop/desktop.h"  /* -Ikernel → kernel/desktop/desktop.h */
#include <stdint.h>

extern volatile uint64_t tick_count;

/* Progress bar geometry – set by draw_splash, used by update_progress */
static int sb_x, sb_y, sb_w;

/* ── Splash screen ─────────────────────────────────────────────────── */

static void draw_splash(void) {
    int sw = (int)fb_get_width();
    int sh = (int)fb_get_height();

    /* Black background */
    gfx_fill_rect(0, 0, sw, sh, 0x000000);

    /* Centered panel */
    int pw = 480, ph = 230;
    int px = (sw - pw) / 2;
    int py = (sh - ph) / 2 - 20;

    gfx_fill_rect(px, py, pw, ph, 0x08101C);
    gfx_draw_rect(px, py, pw, ph, 0x00D4FF);     /* cyan border  */
    gfx_draw_rect(px+2, py+2, pw-4, ph-4, 0x182840); /* inner inset */

    /* Rainbow stripe across top of panel */
    static const uint32_t bars[] = {
        0xFF4444, 0xFF8800, 0xFFCC00, 0x33CC55,
        0x00D4FF, 0x4488FF, 0x9944FF, 0xFF44AA
    };
    int bw = pw / 8;
    for (int i = 0; i < 8; i++)
        gfx_fill_rect(px + i * bw, py, bw, 5, bars[i]);

    /* "OcarinaOs" – double-drawn for a bold look */
    int tx = px + (pw - 9 * 9) / 2;   /* 9 chars × 9px = 81px */
    int ty = py + 18;
    fb_draw_str_at(tx,   ty,   "OcarinaOs", 0x00D4FF, 0x08101C);
    fb_draw_str_at(tx+1, ty,   "OcarinaOs", 0x00D4FF, 0x08101C);
    fb_draw_str_at(tx,   ty+1, "OcarinaOs", 0x004880, 0x08101C); /* shadow */

    /* Tagline */
    fb_draw_str_at(px + 22, ty + 18,
        "v0.8  --  Triple-Personality Hybrid Kernel", 0x888899, 0x08101C);

    /* Personality labels */
    fb_draw_str_at(px + 90,       ty + 36, "Linux",   0xFF9900, 0x08101C);
    fb_draw_str_at(px + 90 + 54,  ty + 36, "*",       0x446677, 0x08101C);
    fb_draw_str_at(px + 90 + 72,  ty + 36, "Windows", 0x00B0F0, 0x08101C);
    fb_draw_str_at(px + 90 + 144, ty + 36, "*",       0x446677, 0x08101C);
    fb_draw_str_at(px + 90 + 162, ty + 36, "macOS",   0xAAAAAA, 0x08101C);

    /* Separator */
    gfx_hline(px + 10, ty + 54, pw - 20, 0x182840);

    /* Status label */
    fb_draw_str_at(px + 22, ty + 66, "Loading system...", 0x446677, 0x08101C);

    /* Progress bar outline */
    sb_x = px + 22;
    sb_y = ty + 82;
    sb_w = pw - 44;
    gfx_draw_rect(sb_x, sb_y, sb_w, 16, 0x1A3050);

    /* F2 hint at bottom of panel */
    fb_draw_str_at(px + 22, py + ph - 22,
        "Press F2 to enter firmware setup", 0x2255AA, 0x08101C);
}

static void update_progress(int pct) {
    int fill = (sb_w - 2) * pct / 100;
    /* Bar body */
    gfx_fill_rect(sb_x + 1, sb_y + 1, fill, 14, 0x0077BB);
    /* Bright leading edge */
    if (fill < sb_w - 2)
        gfx_fill_rect(sb_x + 1 + fill, sb_y + 1, 3, 14, 0x00DDFF);
}

/* ── Entry point ───────────────────────────────────────────────────── */

void boot_flow_run(void) {
    /* Wait for the PIT to fire at least once before drawing */
    while (tick_count == 0)
        __asm__ volatile("hlt");

    draw_splash();

    /* Animate progress bar for ~2 seconds (200 ticks @ 100 Hz).
     * Poll keyboard each tick: F2 → jump to firmware setup. */
    uint64_t start    = tick_count;
    uint64_t dur      = 200;
    uint64_t last_pct = 0;

    while (tick_count - start < dur) {
        /* Non-blocking key check */
        int k = kbd_poll();
        if (k == KBD_KEY_F2) {
            serial_puts("[Boot] F2 pressed – entering firmware setup.\n");
            firmware_enter_setup();   /* does not return */
        }

        uint64_t pct = (tick_count - start) * 100 / dur;
        if (pct != last_pct) {
            update_progress((int)pct);
            last_pct = pct;
        }
        __asm__ volatile("hlt");
    }
    update_progress(100);

    serial_puts("[Boot] Splash done. Starting desktop.\n");
    desktop_start();   /* does not return */
}
