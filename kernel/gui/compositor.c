/*
 * kernel/gui/compositor.c — OcarinaOs RGBA compositor  (P3)
 *
 * Rendering model
 * ───────────────
 * A full-screen backbuffer (g_backbuf, g_sw×g_sh ARGB) is the composite
 * destination.  Surfaces are blended into it.  After compositing the dirty
 * region, that region is copied backbuf → framebuffer, then the software
 * cursor is drawn on the framebuffer only — never into the backbuf.
 *
 * This eliminates cursor ghost trails: cursor erase always reads from the
 * clean (cursor-free) backbuf instead of trying to save/restore FB pixels.
 *
 * Per-frame work:
 *   1. Sort surface table by z (insertion sort — count ≤ 16, negligible).
 *   2. Compute the bounding box of dirty surfaces (pass 1).
 *   3. Re-composite ALL visible surfaces over the dirty region into backbuf.
 *   4. Blit backbuf → framebuffer for the dirty region.
 *   5. Draw cursor on framebuffer (on top, not in backbuf).
 *   6. Call virtio_gpu_flush(bounding_box) once.
 *
 * Alpha blend (Porter-Duff "over", 8-bit fixed-point, no division trick):
 *   out = (src * sa + dst * (255 - sa)) / 255
 *   Division by 255 approximated as (x * 257) >> 16  — exact for 8-bit.
 *
 * BLEND_OPAQUE surfaces skip the blend loop entirely (memcpy-like).
 */

#include "compositor.h"
#include "surface.h"
#include "../../hal/fb.h"
#include "../../hal/gfx.h"
#include "../../hal/serial.h"
#include "../../hal/virtio_gpu.h"
#include "../mm/pmm.h"
#include "../mm/vmm.h"
#include <stdint.h>
#include <stddef.h>

/* PIT tick counter defined in kernel/core/main.c (100 Hz) */
extern volatile uint64_t tick_count;

/* ── Screen geometry cache ───────────────────────────────────────────────── */

static int g_sw = 0;   /* screen width  in pixels */
static int g_sh = 0;   /* screen height in pixels */
static int g_sp = 0;   /* screen pitch  in bytes  */

/* ── Backbuffer ──────────────────────────────────────────────────────────── */
/* Full-screen ARGB composite buffer.  Cursor is NEVER written here.
 * Stride is exactly g_sw pixels (no padding), unlike the framebuffer pitch. */
static uint32_t *g_backbuf = NULL;

/* ── FPS cap ─────────────────────────────────────────────────────────────── */
/* Default 60 fps: min 2 ticks between flushes (100 Hz / 60 ≈ 1.67 → 2).    */
static uint64_t g_last_flush_tick  = 0;
static uint64_t g_ticks_per_frame  = 2;   /* 0 = uncapped */

/* ── Cursor dirty tracking ───────────────────────────────────────────────── */
/* Track the last flushed cursor position so moves force a GPU flush even    */
/* when no window surface has changed.  Initialised to -1 (not yet flushed). */
static int g_cursor_last_x = -1;
static int g_cursor_last_y = -1;

void compositor_set_fps_cap(int fps)
{
    if (fps <= 0) {
        g_ticks_per_frame = 0;
    } else {
        /* Round up: ticks_per_frame = ceil(100 / fps) */
        g_ticks_per_frame = (uint64_t)((100 + fps - 1) / fps);
    }
}

/* ── Init ────────────────────────────────────────────────────────────────── */

void compositor_init(void)
{
    g_sw = (int)fb_get_width();
    g_sh = (int)fb_get_height();
    g_sp = (int)fb_get_pitch();

    /* Allocate full-screen backbuffer (cursor-free composite target) */
    uint64_t npages = ((uint64_t)g_sw * (uint64_t)g_sh * 4u + 0xFFFu) / 0x1000u;
    void *phys = pmm_alloc_contiguous((uint64_t)npages);
    if (phys) {
        g_backbuf = (uint32_t *)phys_to_virt((uint64_t)phys);
        /* Zero the backbuffer so alpha compositing starts from transparent black */
        uint64_t bytes = (uint64_t)g_sw * (uint64_t)g_sh * 4u;
        uint8_t *p = (uint8_t *)g_backbuf;
        for (uint64_t i = 0; i < bytes; i++) p[i] = 0;
        gfx_set_backbuf(g_backbuf, g_sw);
        serial_puts("[Compositor] Backbuffer allocated OK.\n");
    } else {
        serial_puts("[Compositor] WARNING: backbuffer alloc failed, using FB directly.\n");
    }

    serial_puts("[Compositor] Init OK.\n");
}

/* ── Sort ────────────────────────────────────────────────────────────────── */

/* Insertion sort by z ascending — O(n²) fine for n ≤ 16 */
static void sort_by_z(surface_t **arr, int n)
{
    for (int i = 1; i < n; i++) {
        surface_t *key = arr[i];
        int j = i - 1;
        while (j >= 0 && arr[j]->z > key->z) {
            arr[j + 1] = arr[j];
            j--;
        }
        arr[j + 1] = key;
    }
}

/* ── Fast division by 255 ────────────────────────────────────────────────── */
/* (x * 257) >> 16 is exact for x in [0, 255*255] */
static inline uint32_t div255(uint32_t x) { return (x * 257u) >> 16; }

/* ── Blend one surface row into the framebuffer ──────────────────────────── */

/*
 * blend_row_alpha — Porter-Duff "over" blend.
 *
 * premult == 0 (straight alpha):
 *   out_ch = (src_ch * sa + dst_ch * (255 - sa)) / 255
 * premult == 1 (premultiplied alpha, fast path):
 *   out_ch = src_ch + dst_ch * (255 - sa) / 255
 *   (src channels already contain src_ch * sa / 255)
 */
static void blend_row_alpha(const uint32_t *src, int src_w,
                             int fb_col, int fb_row,
                             int blit_w, int premult)
{
    if (fb_row < 0 || fb_row >= g_sh) return;

    /* Composite into backbuf (cursor-free); fall back to FB if not allocated */
    uint32_t *fb_line;
    if (g_backbuf) {
        fb_line = g_backbuf + (uint64_t)fb_row * (uint64_t)g_sw;
    } else {
        fb_line = (uint32_t *)((uint8_t *)fb_get_base() +
                               (uint64_t)fb_row * (uint64_t)g_sp);
    }
    int x0 = fb_col, x1 = fb_col + blit_w;
    if (x0 < 0) { src += -x0; x0 = 0; }
    if (x1 > g_sw) x1 = g_sw;

    if (premult) {
        /* Fast path: src channels already premultiplied */
        for (int x = x0; x < x1; x++) {
            uint32_t spx = src[x - fb_col];
            uint32_t sa  = spx >> 24;

            if (sa == 0)   continue;
            if (sa == 255) { fb_line[x] = spx; continue; }

            uint32_t dpx = fb_line[x];
            uint32_t inv = 255u - sa;

            uint8_t b  = (uint8_t)( (spx        & 0xFF) + div255(( dpx        & 0xFF)*inv));
            uint8_t g2 = (uint8_t)(((spx >>  8) & 0xFF) + div255(((dpx >>  8) & 0xFF)*inv));
            uint8_t r  = (uint8_t)(((spx >> 16) & 0xFF) + div255(((dpx >> 16) & 0xFF)*inv));

            fb_line[x] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g2 << 8) | b;
        }
    } else {
        /* Standard straight-alpha blend */
        for (int x = x0; x < x1; x++) {
            uint32_t spx = src[x - fb_col];
            uint32_t sa  = spx >> 24;

            if (sa == 0)   continue;
            if (sa == 255) { fb_line[x] = spx; continue; }

            uint32_t dpx = fb_line[x];
            uint32_t inv = 255u - sa;

            uint8_t b  = (uint8_t)div255(( spx        & 0xFF)*sa + ( dpx        & 0xFF)*inv);
            uint8_t g2 = (uint8_t)div255(((spx >>  8) & 0xFF)*sa + ((dpx >>  8) & 0xFF)*inv);
            uint8_t r  = (uint8_t)div255(((spx >> 16) & 0xFF)*sa + ((dpx >> 16) & 0xFF)*inv);

            fb_line[x] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g2 << 8) | b;
        }
    }
}

static void blit_row_opaque(const uint32_t *src, int src_w,
                             int fb_col, int fb_row,
                             int blit_w)
{
    if (fb_row < 0 || fb_row >= g_sh) return;

    /* Composite into backbuf (cursor-free); fall back to FB if not allocated */
    uint32_t *fb_line;
    if (g_backbuf) {
        fb_line = g_backbuf + (uint64_t)fb_row * (uint64_t)g_sw;
    } else {
        fb_line = (uint32_t *)((uint8_t *)fb_get_base() +
                               (uint64_t)fb_row * (uint64_t)g_sp);
    }
    int x0 = fb_col, x1 = fb_col + blit_w;
    if (x0 < 0) { src += -x0; x0 = 0; }
    if (x1 > g_sw) x1 = g_sw;

    for (int x = x0; x < x1; x++)
        fb_line[x] = src[x - fb_col];
}

/* ── Dirty bounding box ──────────────────────────────────────────────────── */

typedef struct { int x, y, w, h; int valid; } bbox_t;

static void bbox_union(bbox_t *box, int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) return;
    if (!box->valid) {
        box->x = x; box->y = y; box->w = w; box->h = h;
        box->valid = 1;
        return;
    }
    int x0 = box->x < x ? box->x : x;
    int y0 = box->y < y ? box->y : y;
    int x1 = (box->x + box->w) > (x + w) ? (box->x + box->w) : (x + w);
    int y1 = (box->y + box->h) > (y + h) ? (box->y + box->h) : (y + h);
    box->x = x0; box->y = y0;
    box->w = x1 - x0;
    box->h = y1 - y0;
}

/* Clamp bbox to screen bounds */
static void bbox_clamp(bbox_t *b)
{
    if (b->x < 0) { b->w += b->x; b->x = 0; }
    if (b->y < 0) { b->h += b->y; b->y = 0; }
    if (b->x + b->w > g_sw) b->w = g_sw - b->x;
    if (b->y + b->h > g_sh) b->h = g_sh - b->y;
    if (b->w < 0) b->w = 0;
    if (b->h < 0) b->h = 0;
}

/* ── Composite surface pixels intersecting a screen rect ─────────────────── */
/*
 * Blits the intersection of surface s with box into the framebuffer.
 * Does NOT read or modify dirty flags — caller manages those.
 */
static void composite_surface_in_rect(surface_t *s, const bbox_t *box)
{
    /* Intersection of surface screen rect with the dirty box */
    int x0 = (s->x          > box->x)          ? s->x          : box->x;
    int y0 = (s->y          > box->y)          ? s->y          : box->y;
    int x1 = (s->x + s->w  < box->x + box->w) ? s->x + s->w  : box->x + box->w;
    int y1 = (s->y + s->h  < box->y + box->h) ? s->y + s->h  : box->y + box->h;

    if (x0 >= x1 || y0 >= y1) return;

    int blit_x = x0 - s->x;   /* surface-local x start */
    int blit_y = y0 - s->y;   /* surface-local y start */
    int blit_w = x1 - x0;
    int blit_h = y1 - y0;

    for (int row = 0; row < blit_h; row++) {
        const uint32_t *src_row = s->pixels + (blit_y + row) * s->w + blit_x;
        if (s->blend == BLEND_OPAQUE)
            blit_row_opaque(src_row, blit_w, x0, y0 + row, blit_w);
        else
            blend_row_alpha(src_row, blit_w, x0, y0 + row, blit_w, s->premult);
    }
}

/* ── Backbuffer → Framebuffer blit ───────────────────────────────────────── */
/*
 * Copy a rectangular region from the backbuffer to the linear framebuffer.
 * The cursor is NOT in the backbuf, so after this call the FB is cursor-free;
 * the caller must call gfx_cursor_show() to overlay the cursor on top.
 */
static void blit_backbuf_to_fb(int x, int y, int w, int h)
{
    if (!g_backbuf) return;
    uint8_t *fb_base = (uint8_t *)fb_get_base();
    int x0 = x, x1 = x + w;
    int y0 = y, y1 = y + h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > g_sw) x1 = g_sw;
    if (y1 > g_sh) y1 = g_sh;
    if (x0 >= x1 || y0 >= y1) return;
    int cols = x1 - x0;
    for (int row = y0; row < y1; row++) {
        uint32_t *dst = (uint32_t *)(fb_base + (uint64_t)row * (uint64_t)g_sp) + x0;
        const uint32_t *src = g_backbuf + (uint64_t)row * (uint64_t)g_sw + x0;
        for (int c = 0; c < cols; c++)
            dst[c] = src[c];
    }
}

/* ── Public: flush ───────────────────────────────────────────────────────── */
/*
 * compositor_flush — incremental frame update.
 *
 * Algorithm (two-pass):
 *  Pass 1: Compute the bounding box of all dirty surface rects.
 *          If nothing is dirty → return immediately (cursor untouched).
 *  Pass 2: Re-composite ALL visible surfaces (in z order) over the dirty
 *          region.  This is correct for alpha layers: a low-z surface that
 *          shows through a high-z transparent area is always up-to-date
 *          even if only the high-z surface was dirty.
 *
 * The cursor is hidden only when we are actually about to write pixels,
 * eliminating the 60 Hz hide/show flicker that occurred even on idle frames.
 */
void compositor_flush(void)
{
    /* ── FPS cap ─────────────────────────────────────────────────────────── */
    int do_surfaces = 1;
    if (g_ticks_per_frame > 0) {
        uint64_t now = tick_count;
        if (now - g_last_flush_tick < g_ticks_per_frame) do_surfaces = 0;
        else g_last_flush_tick = now;
    }

    /* ── Cursor movement (not subject to FPS cap) ────────────────────────── */
    int cx = gfx_cursor_get_x(), cy = gfx_cursor_get_y();
    int cursor_moved = (cx != g_cursor_last_x || cy != g_cursor_last_y);
    int cursor_old_x = g_cursor_last_x, cursor_old_y = g_cursor_last_y;
    if (cursor_moved) { g_cursor_last_x = cx; g_cursor_last_y = cy; }

    if (!do_surfaces && !cursor_moved) return;

    /* ── Surface compositing ─────────────────────────────────────────────── */
    /*
     * surf_dirty is built ONLY from surface dirty flags — cursor rects are
     * kept separate.  We never blit the backbuf over cursor rects because the
     * backbuf may be stale (black) during splash / setup wizard, which would
     * paste black rectangles over the cursor and cause the reported flicker.
     * gfx_cursor_move() (called from IRQ12) already drew the cursor correctly
     * using direct FB save/restore, so the FB is always in the right state.
     */
    bbox_t surf_dirty = {0};
    static surface_t *sorted[SURFACE_MAX];
    int n = 0;

    if (do_surfaces) {
        int count = surface_get_count();
        if (count > 0) {
            surface_t **table = surface_get_table();
            for (int i = 0; i < SURFACE_MAX && n < count; i++)
                if (table[i]) sorted[n++] = table[i];
            sort_by_z(sorted, n);

            /* Pass 1: dirty bbox from surfaces */
            for (int i = 0; i < n; i++) {
                surface_t *s = sorted[i];
                if (!s->visible || !s->dirty) continue;
                int dx = s->dirty_full ? s->x : (s->x + s->dx);
                int dy = s->dirty_full ? s->y : (s->y + s->dy);
                int dw = s->dirty_full ? s->w : s->dw;
                int dh = s->dirty_full ? s->h : s->dh;
                bbox_union(&surf_dirty, dx, dy, dw, dh);
            }

            if (surf_dirty.valid) {
                bbox_clamp(&surf_dirty);

                /* Pass 2: re-composite visible surfaces into backbuf */
                for (int i = 0; i < n; i++) {
                    if (!sorted[i]->visible) continue;
                    composite_surface_in_rect(sorted[i], &surf_dirty);
                }
                /* Clear dirty flags */
                for (int i = 0; i < n; i++) {
                    surface_t *s = sorted[i];
                    if (!s->dirty) continue;
                    s->dirty = 0; s->dirty_full = 0;
                    s->dx = s->dy = s->dw = s->dh = 0;
                }

                /* Blit ONLY surface dirty region (never cursor rects).
                 * gfx_cursor_show() redraws the cursor in case the blit
                 * covered it; drawing cursor-on-cursor is harmless.      */
                __asm__ volatile("cli" ::: "memory");
                blit_backbuf_to_fb(surf_dirty.x, surf_dirty.y,
                                   surf_dirty.w, surf_dirty.h);
                gfx_cursor_show();
                __asm__ volatile("sti" ::: "memory");
            }
        }
    }

    /* ── GPU flush ───────────────────────────────────────────────────────── */
    /*
     * Flush surf_dirty ∪ cursor rects in one call.
     * On cursor-only ticks (surf_dirty.valid == 0) ONLY cursor rects are
     * flushed — no backbuf blit is performed, so splash/wizard FB content
     * is never clobbered.  IRQ12 has already painted the correct pixels.
     */
    if (virtio_gpu_active()) {
        bbox_t flush_box = surf_dirty;   /* may be {valid=0} on cursor-only tick */
        if (cursor_moved) {
            if (cursor_old_x >= 0)
                bbox_union(&flush_box, cursor_old_x, cursor_old_y,
                           GFX_CUR_W, GFX_CUR_H);
            bbox_union(&flush_box, cx, cy, GFX_CUR_W, GFX_CUR_H);
        }
        if (flush_box.valid) {
            bbox_clamp(&flush_box);
            if (flush_box.w > 0 && flush_box.h > 0) {
                __asm__ volatile("mfence" ::: "memory");
                virtio_gpu_flush(flush_box.x, flush_box.y,
                                 flush_box.w, flush_box.h);
            }
        }
    }
}

void compositor_flush_full(void)
{
    int count = surface_get_count();
    surface_t **table = surface_get_table();

    static surface_t *sorted[SURFACE_MAX];
    int n = 0;
    for (int i = 0; i < SURFACE_MAX && n < count; i++)
        if (table[i]) sorted[n++] = table[i];

    sort_by_z(sorted, n);

    /* Composite all visible surfaces into backbuf over full screen */
    bbox_t dirty = { .x=0, .y=0, .w=g_sw, .h=g_sh, .valid=1 };
    for (int i = 0; i < n; i++) {
        if (!sorted[i]->visible) continue;
        composite_surface_in_rect(sorted[i], &dirty);
        sorted[i]->dirty = 0; sorted[i]->dirty_full = 0;
        sorted[i]->dx = sorted[i]->dy = sorted[i]->dw = sorted[i]->dh = 0;
    }

    /* Blit full backbuf → framebuffer, then overlay cursor.
     * cli/sti prevents IRQ12 from racing with the show. */
    __asm__ volatile("cli" ::: "memory");
    blit_backbuf_to_fb(0, 0, g_sw, g_sh);
    gfx_cursor_show();
    __asm__ volatile("sti" ::: "memory");

    /* Sync cursor tracking so the next compositor_flush() knows where the
     * cursor was last flushed (avoids a redundant re-flush on next tick). */
    g_cursor_last_x = gfx_cursor_get_x();
    g_cursor_last_y = gfx_cursor_get_y();

    __asm__ volatile("mfence" ::: "memory");
    if (virtio_gpu_active())
        virtio_gpu_flush(0, 0, g_sw, g_sh);
}

/* ── Hit test ────────────────────────────────────────────────────────────── */

surface_t *compositor_get_surface_at(int x, int y)
{
    surface_t **table = surface_get_table();
    int count = surface_get_count();

    /* Build sorted list, iterate top-down (highest z first) */
    static surface_t *sorted[SURFACE_MAX];
    int n = 0;
    for (int i = 0; i < SURFACE_MAX && n < count; i++)
        if (table[i]) sorted[n++] = table[i];

    sort_by_z(sorted, n);

    for (int i = n - 1; i >= 0; i--) {
        surface_t *s = sorted[i];
        if (!s->visible) continue;
        if (x >= s->x && x < s->x + s->w &&
            y >= s->y && y < s->y + s->h)
            return s;
    }
    return NULL;
}