/*
 * kernel/gui/surface.c — OcarinaOs pixel surface implementation
 *
 * Allocator: pmm_alloc_contiguous(n_pages) for pixel buffers.
 * Header pool: static array of SURFACE_MAX entries — no heap needed.
 *
 * pixel buffer size = w * h * 4 bytes, rounded up to page boundary.
 */

#include "surface.h"
#include "../../hal/serial.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/mm/vmm.h"
#include <stdint.h>
#include <stddef.h>

/* ── Static header pool ──────────────────────────────────────────────────── */

static surface_t  g_pool[SURFACE_MAX];
static int        g_used[SURFACE_MAX];   /* 1 = slot occupied */
static int        g_count = 0;           /* number of live surfaces */

/* ── Helpers ─────────────────────────────────────────────────────────────── */

static void mem_zero(void *ptr, int bytes)
{
    uint8_t *p = (uint8_t *)ptr;
    for (int i = 0; i < bytes; i++) p[i] = 0;
}

/* Round up n bytes to whole 4 KiB pages */
static int pages_for(int w, int h)
{
    int bytes = w * h * 4;
    return (bytes + 4095) / 4096;
}

/* ── Lifecycle ───────────────────────────────────────────────────────────── */

surface_t *surface_create(int x, int y, int w, int h, int z, blend_mode_t blend)
{
    if (w <= 0 || h <= 0) return NULL;
    if (g_count >= SURFACE_MAX) {
        serial_puts("[Surface] Table full.\n");
        return NULL;
    }

    /* Find a free slot in the pool */
    int slot = -1;
    for (int i = 0; i < SURFACE_MAX; i++) {
        if (!g_used[i]) { slot = i; break; }
    }
    if (slot < 0) return NULL;

    int npages = pages_for(w, h);

    /* Allocate pixel buffer — physically contiguous pages */
    void *phys = pmm_alloc_contiguous(npages);
    if (!phys) {
        serial_puts("[Surface] OOM for pixel buffer.\n");
        return NULL;
    }

    uint32_t *pixels = (uint32_t *)phys_to_virt((uint64_t)phys);

    /* Zero the buffer (fully transparent black) */
    mem_zero(pixels, npages * 4096);

    surface_t *s = &g_pool[slot];
    s->pixels     = pixels;
    s->x          = x;
    s->y          = y;
    s->w          = w;
    s->h          = h;
    s->z          = z;
    s->visible    = 1;
    s->dirty      = 1;
    s->dirty_full = 1;
    s->dx = s->dy = 0;
    s->dw = w; s->dh = h;
    s->blend      = blend;
    s->_pages     = npages;

    g_used[slot] = 1;
    g_count++;
    return s;
}

void surface_destroy(surface_t *s)
{
    if (!s) return;
    for (int i = 0; i < SURFACE_MAX; i++) {
        if (&g_pool[i] == s && g_used[i]) {
            /* Convert virtual pixel ptr back to physical for pmm_free */
            uint64_t phys = virt_to_phys((uint64_t)(uintptr_t)s->pixels);
            pmm_free_contiguous((void *)phys, s->_pages);
            mem_zero(s, sizeof(surface_t));
            g_used[i] = 0;
            g_count--;
            return;
        }
    }
}

/* ── Drawing ─────────────────────────────────────────────────────────────── */

void surface_fill(surface_t *s, int rx, int ry, int rw, int rh, uint32_t bgra)
{
    if (!s || !s->pixels) return;

    /* Clip to surface bounds */
    if (rx < 0)          { rw += rx; rx = 0; }
    if (ry < 0)          { rh += ry; ry = 0; }
    if (rx + rw > s->w)  rw = s->w - rx;
    if (ry + rh > s->h)  rh = s->h - ry;
    if (rw <= 0 || rh <= 0) return;

    for (int row = ry; row < ry + rh; row++) {
        uint32_t *line = s->pixels + row * s->w + rx;
        for (int col = 0; col < rw; col++)
            line[col] = bgra;
    }

    surface_mark_dirty_rect(s, rx, ry, rw, rh);
}

void surface_blit(surface_t *dst, int dx, int dy,
                  const surface_t *src, int sx, int sy, int sw, int sh)
{
    if (!dst || !src || !dst->pixels || !src->pixels) return;

    /* Clip source region */
    if (sx < 0)          { dx -= sx; sw += sx; sx = 0; }
    if (sy < 0)          { dy -= sy; sh += sy; sy = 0; }
    if (sx + sw > src->w) sw = src->w - sx;
    if (sy + sh > src->h) sh = src->h - sy;

    /* Clip destination */
    if (dx < 0)          { sx -= dx; sw += dx; dx = 0; }
    if (dy < 0)          { sy -= dy; sh += dy; dy = 0; }
    if (dx + sw > dst->w) sw = dst->w - dx;
    if (dy + sh > dst->h) sh = dst->h - dy;

    if (sw <= 0 || sh <= 0) return;

    for (int row = 0; row < sh; row++) {
        const uint32_t *sline = src->pixels + (sy + row) * src->w + sx;
        uint32_t       *dline = dst->pixels + (dy + row) * dst->w + dx;

        if (src->blend == BLEND_OPAQUE) {
            for (int col = 0; col < sw; col++)
                dline[col] = sline[col];
        } else {
            /* Porter-Duff "over" */
            for (int col = 0; col < sw; col++) {
                uint32_t spx = sline[col];
                uint32_t sa  = (spx >> 24) & 0xFF;
                if (sa == 0)   { continue; }
                if (sa == 255) { dline[col] = spx; continue; }
                uint32_t dpx = dline[col];
                uint32_t inv = 255u - sa;
                uint8_t  b   = (uint8_t)((( spx        & 0xFF)*sa + ( dpx        & 0xFF)*inv)/255u);
                uint8_t  g2  = (uint8_t)((((spx >>  8) & 0xFF)*sa + ((dpx >>  8) & 0xFF)*inv)/255u);
                uint8_t  r   = (uint8_t)((((spx >> 16) & 0xFF)*sa + ((dpx >> 16) & 0xFF)*inv)/255u);
                dline[col] = ((uint32_t)0xFF << 24) | ((uint32_t)r << 16) |
                             ((uint32_t)g2 << 8) | b;
            }
        }
    }

    surface_mark_dirty_rect(dst, dx, dy, sw, sh);
}

void surface_mark_dirty_rect(surface_t *s, int rx, int ry, int rw, int rh)
{
    if (!s) return;
    s->dirty = 1;
    if (s->dirty_full) return;   /* already full dirty */

    if (s->dw == 0 || s->dh == 0) {
        /* First dirty rect */
        s->dx = rx; s->dy = ry; s->dw = rw; s->dh = rh;
    } else {
        /* Union with existing dirty rect */
        int x0 = s->dx < rx ? s->dx : rx;
        int y0 = s->dy < ry ? s->dy : ry;
        int x1 = (s->dx + s->dw) > (rx + rw) ? (s->dx + s->dw) : (rx + rw);
        int y1 = (s->dy + s->dh) > (ry + rh) ? (s->dy + s->dh) : (ry + rh);
        s->dx = x0; s->dy = y0;
        s->dw = x1 - x0;
        s->dh = y1 - y0;
    }
}

/* ── Premultiplied alpha ─────────────────────────────────────────────────── */

/*
 * surface_premultiply — convert pixels from straight to premultiplied alpha.
 *
 * Fast div255: (x * 257) >> 16  — exact for x in [0, 255*255].
 * After conversion s->premult is set to 1 to signal the compositor.
 */
void surface_premultiply(surface_t *s)
{
    if (!s || !s->pixels || s->premult) return;

    int total = s->w * s->h;
    uint32_t *p = s->pixels;
    for (int i = 0; i < total; i++) {
        uint32_t px2 = p[i];
        uint32_t a   = px2 >> 24;
        if (a == 255 || a == 0) continue;   /* already correct for these */
        uint8_t b = (uint8_t)(((px2        & 0xFF) * a * 257u) >> 16);
        uint8_t g2= (uint8_t)((((px2 >> 8) & 0xFF) * a * 257u) >> 16);
        uint8_t r = (uint8_t)((((px2 >>16) & 0xFF) * a * 257u) >> 16);
        p[i] = ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g2 << 8) | b;
    }
    s->premult = 1;
}

/* ── Table access ────────────────────────────────────────────────────────── */

surface_t **surface_get_table(void)
{
    /* Return pointers to used slots */
    static surface_t *ptrs[SURFACE_MAX];
    int n = 0;
    for (int i = 0; i < SURFACE_MAX; i++)
        if (g_used[i]) ptrs[n++] = &g_pool[i];
    while (n < SURFACE_MAX) ptrs[n++] = NULL;
    return ptrs;
}

int surface_get_count(void) { return g_count; }
