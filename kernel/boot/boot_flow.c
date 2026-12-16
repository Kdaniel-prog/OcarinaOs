/*
 * kernel/boot/boot_flow.c — OcarinaOs boot splash
 *
 * Splash: logo + gradient progress bar + title text while kmain initializes.
 * All drawing uses kernel/drivers/gpu only; the userspace compositor takes over.
 */

#include "boot_flow.h"
#include "drivers/gpu/fb.h"
#include "drivers/gpu/gfx.h"
#include "drivers/gpu/font_atlas.h"
#include "assets/images/logo_data.h"
#include "assets/images/title_text.h"
#include <stdint.h>


/* ── Palette (0xRRGGBB — alpha byte unused by gfx_fill_rect on FB path) ── */
#define COL_BG          0x000000
#define COL_BAR_BG      0x0A0F18
#define COL_BAR_EDGE    0x112233
#define COL_BAR_LO      0x0055AA
#define COL_BAR_HI      0x48BDE5
#define COL_BAR_SHINE   0x9EEEFF
#define COL_STEP_PEND   0x1A3A55

/* ── Colour lerp ─────────────────────────────────────────────────────────── */
static uint32_t lerp_col(uint32_t a, uint32_t b, int t, int max) {
    if (max <= 0) return b;
    int ra=(a>>16)&0xFF, ga=(a>>8)&0xFF, ba=a&0xFF;
    int rb=(b>>16)&0xFF, gb=(b>>8)&0xFF, bb=b&0xFF;
    return (uint32_t)(((ra+(rb-ra)*t/max)<<16) |
                      ((ga+(gb-ga)*t/max)<< 8) |
                       (ba+(bb-ba)*t/max));
}

/* ── Layout globals ──────────────────────────────────────────────────────── */
static int g_sw, g_sh;
static int g_bar_x, g_bar_y, g_bar_w, g_bar_h;
static int g_step_x, g_step_y;

/* ── Text helper ─────────────────────────────────────────────────────────── */
static void draw_str(int x, int y, const char *s, uint32_t fg, int size_px) {
    /* bg = 0xFF000000 → transparent mode (composite on existing pixels) */
    font_atlas_draw_str(x, y, s, fg, 0xFF000000u, size_px);
}

/* ════════════════════════════════════════════════════════════════════════════
 * boot_logo_draw_small — box-filter renderer for the ocarina logo image.
 * Exported via boot_flow.h so setup wizard sidebar can use it.
 * Alpha = 255 - min(r,g,b): pure-black pixels are fully transparent.
 * ════════════════════════════════════════════════════════════════════════════ */
void boot_logo_draw_small(int cx, int cy, int tgt_w, int tgt_h) {
    int x0 = cx - tgt_w/2, y0 = cy - tgt_h/2;
    uint64_t sw = fb_get_width(), sh = fb_get_height(), pitch = fb_get_pitch();
    uint8_t *base = fb_get_base();
    for (int dy = 0; dy < tgt_h; dy++) {
        int sy0 = dy*logo_h/tgt_h, sy1 = (dy+1)*logo_h/tgt_h;
        if (sy1 <= sy0) sy1 = sy0+1;
        for (int dx = 0; dx < tgt_w; dx++) {
            int sx0 = dx*logo_w/tgt_w, sx1 = (dx+1)*logo_w/tgt_w;
            if (sx1 <= sx0) sx1 = sx0+1;
            uint32_t sr=0,sg=0,sb=0,cnt=0;
            for (int sy=sy0; sy<sy1; sy++)
                for (int sx=sx0; sx<sx1; sx++) {
                    uint32_t px=logo_pixels[(uint32_t)sy*(uint32_t)logo_w+(uint32_t)sx];
                    sr+=(px>>16)&0xFF; sg+=(px>>8)&0xFF; sb+=px&0xFF; cnt++;
                }
            uint8_t r=(uint8_t)(sr/cnt), g=(uint8_t)(sg/cnt), b=(uint8_t)(sb/cnt);
            uint8_t mn=(r<g)?(r<b?r:b):(g<b?g:b);
            int alpha=255-(int)mn;
            if (alpha<=3) continue;
            int fx=x0+dx, fy=y0+dy;
            if ((uint64_t)fx>=sw || (uint64_t)fy>=sh) continue;
            if (alpha>=252) {
                ((uint32_t*)(base+(uint64_t)fy*pitch))[fx]=
                    ((uint32_t)r<<16)|((uint32_t)g<<8)|b;
            } else {
                uint32_t cur=((uint32_t*)(base+(uint64_t)fy*pitch))[fx];
                ((uint32_t*)(base+(uint64_t)fy*pitch))[fx]=
                    (((uint32_t)(uint8_t)((r*alpha+((cur>>16)&0xFF)*(255-alpha))/255))<<16)|
                    (((uint32_t)(uint8_t)((g*alpha+((cur>> 8)&0xFF)*(255-alpha))/255))<< 8)|
                     ((uint32_t)(uint8_t)((b*alpha+( cur      &0xFF)*(255-alpha))/255));
            }
        }
    }
}

static void draw_logo(int cx, int cy) {
    boot_logo_draw_small(cx, cy, 480, 320);
}

/* Draw ARGB image centered at (cx,cy) */
static void draw_image_argb(int cx, int cy, const uint32_t *pixels, int iw, int ih) {
    uint64_t sw=fb_get_width(), sh=fb_get_height(), pitch=fb_get_pitch();
    uint8_t *base=fb_get_base();
    int x0=cx-iw/2, y0=cy-ih/2;
    for (int dy=0; dy<ih; dy++) for (int dx=0; dx<iw; dx++) {
        uint32_t px=pixels[(uint32_t)dy*(uint32_t)iw+(uint32_t)dx];
        uint8_t a=(uint8_t)(px>>24); if (!a) continue;
        int fx=x0+dx, fy=y0+dy;
        if ((uint64_t)fx>=sw || (uint64_t)fy>=sh) continue;
        uint8_t sr=(uint8_t)(px>>16),sg=(uint8_t)(px>>8),sb=(uint8_t)px;
        uint32_t cur=((uint32_t*)(base+(uint64_t)fy*pitch))[fx];
        ((uint32_t*)(base+(uint64_t)fy*pitch))[fx]=
            (((uint32_t)(uint8_t)((sr*a+((cur>>16)&0xFF)*(255-a))/255))<<16)|
            (((uint32_t)(uint8_t)((sg*a+((cur>> 8)&0xFF)*(255-a))/255))<< 8)|
             ((uint32_t)(uint8_t)((sb*a+( cur      &0xFF)*(255-a))/255));
    }
}

/* ════════════════════════════════════════════════════════════════════════════
 * Progress bar + step label
 * ════════════════════════════════════════════════════════════════════════════ */
static void draw_progress_bar(int pct) {
    gfx_fill_rect(g_bar_x, g_bar_y, g_bar_w, g_bar_h, COL_BAR_BG);
    gfx_draw_rect(g_bar_x, g_bar_y, g_bar_w, g_bar_h, COL_BAR_EDGE);
    if (pct <= 0) return;
    int iw=(g_bar_w-2)*pct/100; if (iw<1) iw=1;
    int ix=g_bar_x+1, iy=g_bar_y+1, ih=g_bar_h-2;
    /* gradient fill */
    for (int i=0; i<iw; i++)
        gfx_fill_rect(ix+i, iy, 1, ih, lerp_col(COL_BAR_LO, COL_BAR_HI, i, iw-1));
    /* shine line on top pixel row */
    uint8_t *base=fb_get_base(); uint64_t pitch=fb_get_pitch();
    if (base)
        for (int i=0; i<iw; i++)
            ((uint32_t*)(base+(uint64_t)iy*pitch))[ix+i] =
                lerp_col(COL_BAR_LO, COL_BAR_SHINE, i, iw-1);
    if (iw>0) gfx_fill_rect(ix+iw-1, iy, 1, ih, COL_BAR_HI);
}

static void draw_step_label(const char *label) {
    gfx_fill_rect(g_step_x, g_step_y-2, g_bar_w+80, 20, COL_BG);
    draw_str(g_step_x, g_step_y, label, COL_STEP_PEND, 14);
}

static void update_splash(int pct, const char *label) {
    draw_progress_bar(pct);
    draw_step_label(label);
}

/* ════════════════════════════════════════════════════════════════════════════
 * Static splash frame (logo + bar layout + title text)
 * ════════════════════════════════════════════════════════════════════════════ */
static void draw_splash_static(void) {
    g_sw=(int)fb_get_width();
    g_sh=(int)fb_get_height();
    gfx_fill_rect(0, 0, g_sw, g_sh, COL_BG);

    int center_x=g_sw/2;

    draw_logo(center_x, g_sh*25/100);

    g_bar_w=360; g_bar_h=6;
    g_bar_x=(g_sw-g_bar_w)/2;
    g_bar_y=g_sh*60/100;
    g_step_x=g_bar_x;
    g_step_y=g_bar_y+g_bar_h+10;

    draw_progress_bar(0);
    draw_image_argb(center_x, g_sh*87/100, title_text_pixels, title_text_w, title_text_h);
}

/* ════════════════════════════════════════════════════════════════════════════
 * Public API — called from kmain during real subsystem initialisation
 * ════════════════════════════════════════════════════════════════════════════ */

/* Draw the static splash frame.  Call once, right after fb_init(). */
void boot_splash_init(void) {
    font_atlas_init(14);
    draw_splash_static();
    update_splash(0, "Initializing...");
}

/* Instantly advance the progress bar to pct and update the step label.
 * Safe to call from the main kernel thread — no sched_yield inside. */
void boot_splash_step(int pct, const char *label) {
    update_splash(pct, label);
}
