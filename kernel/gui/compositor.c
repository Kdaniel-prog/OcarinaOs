/*
 * kernel/gui/compositor.c — OcarinaOs RGBA compositor  (P3)
 *
 * Rendering model
 * ───────────────
 * The GOP linear framebuffer IS the front buffer.  Surfaces are blended
 * directly into it.  No separate back-buffer is kept — memory is tight
 * in a freestanding kernel and QEMU's VirtIO-GPU reads the framebuffer
 * physical pages directly after RESOURCE_ATTACH_BACKING.
 *
 * Per-frame work:
 *   1. Sort surface table by z (insertion sort — count ≤ 16, negligible).
 *   2. For each visible dirty surface, blend its dirty sub-rect into the
 *      framebuffer at the surface's screen position.
 *   3. Union all blended screen rects into one bounding box.
 *   4. Call virtio_gpu_flush(bounding_box) once.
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
#include "../../hal/serial.h"
#include "../../hal/virtio_gpu.h"
#include <stdint.h>
#include <stddef.h>

/* PIT tick counter defined in kernel/core/main.c (100 Hz) */
extern volatile uint64_t tick_count;

/* ── Screen geometry cache ───────────────────────────────────────────────── */

static int g_sw = 0;   /* screen width  in pixels */
static int g_sh = 0;   /* screen height in pixels */
static int g_sp = 0;   /* screen pitch  in bytes  */

/* ── FPS cap ─────────────────────────────────────────────────────────────── */
/* Default 60 fps: min 2 ticks between flushes (100 Hz / 60 ≈ 1.67 → 2).    */
static uint64_t g_last_flush_tick  = 0;
static uint64_t g_ticks_per_frame  = 2;   /* 0 = uncapped */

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

    uint32_t *fb_line = (uint32_t *)((uint8_t *)fb_get_base() +
                                     (uint64_t)fb_row * (uint64_t)g_sp);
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

    uint32_t *fb_line = (uint32_t *)((uint8_t *)fb_get_base() +
                                     (uint64_t)fb_row * (uint64_t)g_sp);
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

/* ── Internal composite one surface ─────────────────────────────────────── */

static void composite_surface(surface_t *s, bbox_t *dirty_box)
{
    /* Determine the sub-rect to blit (surface-local coords) */
    int bx, by, bw, bh;
    if (s->dirty_full) {
        bx = 0; by = 0; bw = s->w; bh = s->h;
    } else {
        bx = s->dx; by = s->dy; bw = s->dw; bh = s->dh;
    }

    /* Clip to surface bounds */
    if (bx < 0)          { bw += bx; bx = 0; }
    if (by < 0)          { bh += by; by = 0; }
    if (bx + bw > s->w)  bw = s->w - bx;
    if (by + bh > s->h)  bh = s->h - by;
    if (bw <= 0 || bh <= 0) return;

    /* Screen position of the dirty sub-rect */
    int sx = s->x + bx;
    int sy = s->y + by;

    /* Blit each row */
    for (int row = 0; row < bh; row++) {
        const uint32_t *src_row = s->pixels + (by + row) * s->w + bx;

        if (s->blend == BLEND_OPAQUE)
            blit_row_opaque(src_row, bw, sx, sy + row, bw);
        else
            blend_row_alpha(src_row, bw, sx, sy + row, bw, s->premult);
    }

    /* Expand the dirty bounding box */
    bbox_union(dirty_box, sx, sy, bw, bh);

    /* Clear dirty flags */
    s->dirty      = 0;
    s->dirty_full = 0;
    s->dx = s->dy = s->dw = s->dh = 0;
}

/* ── Public: flush ───────────────────────────────────────────────────────── */

void compositor_flush(void)
{
    /* FPS cap: skip flush if not enough PIT ticks have elapsed */
    if (g_ticks_per_frame > 0) {
        uint64_t now = tick_count;
        if (now - g_last_flush_tick < g_ticks_per_frame) return;
        g_last_flush_tick = now;
    }

    int count = surface_get_count();
    if (count == 0) return;

    /* Collect live surface pointers */
    surface_t **table = surface_get_table();

    /* Build a local sorted copy (don't mutate the table order here) */
    static surface_t *sorted[SURFACE_MAX];
    int n = 0;
    for (int i = 0; i < SURFACE_MAX && n < count; i++)
        if (table[i]) sorted[n++] = table[i];

    sort_by_z(sorted, n);

    bbox_t dirty = {0};

    for (int i = 0; i < n; i++) {
        surface_t *s = sorted[i];
        if (!s->visible || !s->dirty) continue;
        composite_surface(s, &dirty);
    }

    if (!dirty.valid) return;   /* nothing was dirty */

    bbox_clamp(&dirty);
    if (dirty.w <= 0 || dirty.h <= 0) return;

    if (virtio_gpu_active())
        virtio_gpu_flush(dirty.x, dirty.y, dirty.w, dirty.h);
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

    for (int i = 0; i < n; i++) {
        if (!sorted[i]->visible) continue;
        /* Force full dirty so composite_surface blits everything */
        sorted[i]->dirty      = 1;
        sorted[i]->dirty_full = 1;
    }

    bbox_t dirty = { .x=0, .y=0, .w=g_sw, .h=g_sh, .valid=1 };

    for (int i = 0; i < n; i++) {
        surface_t *s = sorted[i];
        if (!s->visible) continue;
        composite_surface(s, &dirty);
    }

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