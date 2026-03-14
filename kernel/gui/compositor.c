/*
 * kernel/gui/compositor.c — OcarinaOs RGBA compositor  (P3-P6)
 *
 * Implements surface-based compositing with an optional VirtIO-GPU flush
 * path.  See compositor.h for the public API.
 *
 * Rendering model
 * ───────────────
 * The framebuffer is treated as the final composited image.  Each call to
 * compositor_flush() walks the surface table in ascending z-order and
 * Porter-Duff "over"-blends every dirty surface into the framebuffer.
 *
 * A full-screen back-buffer is NOT maintained: dirty surfaces are blended
 * directly.  This keeps memory use to per-surface pixel buffers only.
 *
 * Alpha blending formula (per channel, 8-bit fixed-point):
 *   out = src_c * src_a / 255 + dst_c * (255 - src_a) / 255
 *
 * VirtIO path (P6)
 * ────────────────
 * After all blending is done, if virtio_gpu_active() returns non-zero,
 * virtio_gpu_flush(0, 0, w, h) is called once.  The VirtIO driver handles
 * TRANSFER_TO_HOST_2D + RESOURCE_FLUSH internally.
 *
 * No separate memcpy is needed because the VirtIO resource was attached
 * directly to the GOP framebuffer physical address during init.
 */

#include "compositor.h"
#include "../../hal/fb.h"
#include "../../hal/serial.h"
#include "../../hal/virtio_gpu.h"
#include "../../kernel/mm/heap.h"
#include <stdint.h>
#include <stddef.h>

/* ── Internal surface table ──────────────────────────────────────────────── */

static compositor_surface_t *g_surfaces[COMPOSITOR_MAX_SURFACES];
static int g_surface_count = 0;

static int g_screen_w = 0;
static int g_screen_h = 0;
static int g_screen_pitch = 0;   /* in bytes */

/* ── Init ────────────────────────────────────────────────────────────────── */

void compositor_init(void)
{
    g_screen_w     = (int)fb_get_width();
    g_screen_h     = (int)fb_get_height();
    g_screen_pitch = (int)fb_get_pitch();
    g_surface_count = 0;
    for (int i = 0; i < COMPOSITOR_MAX_SURFACES; i++) g_surfaces[i] = NULL;
    serial_puts("[Compositor] Init. Screen ");
    /* minimal serial log without printf */
    char buf[12];
    int n = 0;
    int tmp = g_screen_w;
    if (tmp == 0) { buf[n++] = '0'; } else {
        char rev[10]; int r=0;
        while(tmp>0){rev[r++]='0'+tmp%10;tmp/=10;}
        while(r>0) buf[n++]=rev[--r];
    }
    buf[n++] = 'x'; tmp = g_screen_h; n=0;
    /* reuse buf from scratch for height */
    char buf2[24]; int m=0;
    int ww=g_screen_w, hh=g_screen_h;
    char wr[10],hr[10]; int wi=0,hi2=0;
    while(ww>0){wr[wi++]='0'+ww%10;ww/=10;} if(!wi)wr[wi++]='0';
    while(hh>0){hr[hi2++]='0'+hh%10;hh/=10;} if(!hi2)hr[hi2++]='0';
    for(int i=wi-1;i>=0;i--) buf2[m++]=wr[i];
    buf2[m++]='x';
    for(int i=hi2-1;i>=0;i--) buf2[m++]=hr[i];
    buf2[m++]='\n'; buf2[m]='\0';
    serial_puts(buf2);
}

/* ── Surface lifecycle ───────────────────────────────────────────────────── */

compositor_surface_t *compositor_create_surface(int x, int y, int w, int h, int z)
{
    if (g_surface_count >= COMPOSITOR_MAX_SURFACES) {
        serial_puts("[Compositor] Surface table full.\n");
        return NULL;
    }
    if (w <= 0 || h <= 0) return NULL;

    compositor_surface_t *s = (compositor_surface_t *)kmalloc(sizeof(compositor_surface_t));
    if (!s) { serial_puts("[Compositor] OOM for surface header.\n"); return NULL; }

    uint32_t *px = (uint32_t *)kmalloc((uint32_t)(w * h) * 4);
    if (!px) { kfree(s); serial_puts("[Compositor] OOM for surface pixels.\n"); return NULL; }

    /* zero-initialise (fully transparent black) */
    for (int i = 0; i < w * h; i++) px[i] = 0x00000000;

    s->pixels  = px;
    s->x = x; s->y = y;
    s->w = w; s->h = h;
    s->z = z;
    s->visible = 1;
    s->dirty   = 1;   /* first flush paints the (blank) surface */

    g_surfaces[g_surface_count++] = s;
    return s;
}

void compositor_destroy_surface(compositor_surface_t *s)
{
    if (!s) return;
    for (int i = 0; i < g_surface_count; i++) {
        if (g_surfaces[i] == s) {
            kfree(s->pixels);
            kfree(s);
            /* compact table */
            for (int j = i; j < g_surface_count - 1; j++)
                g_surfaces[j] = g_surfaces[j + 1];
            g_surfaces[--g_surface_count] = NULL;
            return;
        }
    }
}

/* ── Drawing helpers ─────────────────────────────────────────────────────── */

void compositor_fill(compositor_surface_t *s,
                     int rx, int ry, int rw, int rh,
                     uint32_t bgra)
{
    if (!s || !s->pixels) return;
    /* clip to surface bounds */
    if (rx < 0) { rw += rx; rx = 0; }
    if (ry < 0) { rh += ry; ry = 0; }
    if (rx + rw > s->w) rw = s->w - rx;
    if (ry + rh > s->h) rh = s->h - ry;
    if (rw <= 0 || rh <= 0) return;

    for (int row = ry; row < ry + rh; row++) {
        uint32_t *line = s->pixels + row * s->w + rx;
        for (int col = 0; col < rw; col++) line[col] = bgra;
    }
    s->dirty = 1;
}

/* ── Sort helpers ────────────────────────────────────────────────────────── */

/* Simple insertion sort on g_surfaces[] by z-value (ascending).
 * Called once per flush; surface count is small. */
static void sort_surfaces_by_z(void)
{
    for (int i = 1; i < g_surface_count; i++) {
        compositor_surface_t *key = g_surfaces[i];
        int j = i - 1;
        while (j >= 0 && g_surfaces[j]->z > key->z) {
            g_surfaces[j + 1] = g_surfaces[j];
            j--;
        }
        g_surfaces[j + 1] = key;
    }
}

/* ── Alpha blend one surface row into framebuffer ────────────────────────── */

/*
 * Blend surface row src_row (width pixels) into the framebuffer at screen
 * row fb_row starting at column fb_col.
 * Framebuffer format: BGRX / BGRA 32-bit, stride = g_screen_pitch bytes.
 */
static void blend_row(const uint32_t *src_row, int width,
                      int fb_col, int fb_row)
{
    if (fb_row < 0 || fb_row >= g_screen_h) return;

    uint8_t *fb_base  = fb_get_base();
    uint32_t *fb_line = (uint32_t *)(fb_base + (uint64_t)fb_row * (uint64_t)g_screen_pitch);

    int x0 = fb_col;
    int x1 = fb_col + width;
    if (x0 < 0) { src_row -= x0; x0 = 0; }
    if (x1 > g_screen_w) x1 = g_screen_w;

    for (int x = x0; x < x1; x++) {
        uint32_t src = src_row[x - fb_col];
        uint8_t sa   = (uint8_t)(src >> 24);

        if (sa == 0)   continue;          /* fully transparent — skip */
        if (sa == 255) { fb_line[x] = src; continue; }  /* opaque fast path */

        /* Porter-Duff "over": out = src*sa + dst*(255-sa), all /255 */
        uint32_t dst = fb_line[x];
        uint32_t inv = 255u - sa;

        uint8_t rb = (uint8_t)((((src)       & 0xFF) * sa +
                                ((dst)       & 0xFF) * inv) / 255u);
        uint8_t gb = (uint8_t)((((src >>  8) & 0xFF) * sa +
                                ((dst >>  8) & 0xFF) * inv) / 255u);
        uint8_t bb = (uint8_t)((((src >> 16) & 0xFF) * sa +
                                ((dst >> 16) & 0xFF) * inv) / 255u);

        fb_line[x] = ((uint32_t)bb << 16) | ((uint32_t)gb << 8) | rb;
    }
}

/* ── Flush ───────────────────────────────────────────────────────────────── */

void compositor_flush(void)
{
    if (g_surface_count == 0) {
        /* Nothing to composite — still kick VirtIO if active so a blank
         * frame is shown rather than a stale framebuffer. */
        if (virtio_gpu_active())
            virtio_gpu_flush(0, 0, g_screen_w, g_screen_h);
        return;
    }

    sort_surfaces_by_z();

    int any_dirty = 0;

    for (int i = 0; i < g_surface_count; i++) {
        compositor_surface_t *s = g_surfaces[i];
        if (!s || !s->visible || !s->dirty) continue;

        any_dirty = 1;

        /* Blit every row of the surface into the framebuffer */
        for (int row = 0; row < s->h; row++) {
            int fb_row = s->y + row;
            blend_row(s->pixels + row * s->w, s->w, s->x, fb_row);
        }

        s->dirty = 0;
    }

    /*
     * P6: push to display via VirtIO-GPU.
     *
     * We always flush the full screen when anything was dirty.
     * A dirty-rect optimisation (tracking the union of all dirty surface
     * bounding boxes) is left as a future improvement.
     */
    if (any_dirty && virtio_gpu_active())
        virtio_gpu_flush(0, 0, g_screen_w, g_screen_h);
}
