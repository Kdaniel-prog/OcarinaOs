/*
 * kernel/gui/surface.h — OcarinaOs pixel surface
 *
 * A surface is an off-screen BGRA pixel buffer owned by a window,
 * widget, or the desktop.  The compositor blends all surfaces into
 * the framebuffer each frame.
 *
 * Memory: pixel buffers are allocated from pmm_alloc_contiguous()
 * (page-granular).  The surface header itself comes from a small
 * static pool so no heap allocator is required.
 */

#ifndef SURFACE_H
#define SURFACE_H

#include <stdint.h>

#define SURFACE_MAX  16          /* max live surfaces at once          */

/* Alpha blend mode — how this surface is composited over what is below */
typedef enum {
    BLEND_OPAQUE  = 0,           /* ignore alpha channel, write src    */
    BLEND_ALPHA   = 1,           /* porter-duff "over"                 */
} blend_mode_t;

typedef struct {
    uint32_t    *pixels;         /* BGRA 32-bit, w×h, row-major        */
    int          x, y;           /* screen position                    */
    int          w, h;           /* dimensions in pixels               */
    int          z;              /* paint order, higher = on top       */
    int          visible;        /* 0 = skip during flush              */
    int          dirty;          /* needs re-composite this frame      */
    blend_mode_t blend;          /* compositing mode                   */
    int          premult;        /* 1 = pixels are premultiplied alpha */

    /* Dirty sub-rect — only this area needs re-blending.
     * If dirty_full == 1, blit the whole surface.                     */
    int          dirty_full;
    int          dx, dy, dw, dh; /* dirty sub-rect (surface-local)     */

    /* Internal: how many pages were allocated for pixels              */
    int          _pages;
} surface_t;

/* ── Lifecycle ────────────────────────────────────────────────────────────── */

/*
 * surface_create — allocate pixel buffer (pmm_alloc_contiguous) and
 * register in the global table.
 * Returns NULL if the table is full or OOM.
 * Pixel buffer is zeroed (fully transparent black).
 */
surface_t *surface_create(int x, int y, int w, int h, int z, blend_mode_t blend);

/*
 * surface_destroy — free pixel buffer and remove from table.
 * Safe to call with NULL.
 */
void surface_destroy(surface_t *s);

/* ── Drawing ──────────────────────────────────────────────────────────────── */

/*
 * surface_fill — fill a rectangle with a solid BGRA colour.
 * Coordinates relative to surface origin.  Clipped to surface bounds.
 * Marks the affected sub-rect dirty.
 */
void surface_fill(surface_t *s, int rx, int ry, int rw, int rh, uint32_t bgra);

/*
 * surface_blit — copy pixels from src into dst at (dx,dy).
 * src pixels with alpha=0 are skipped (BLEND_ALPHA src only).
 * Marks dst dirty.
 */
void surface_blit(surface_t *dst, int dx, int dy,
                  const surface_t *src, int sx, int sy, int sw, int sh);

/*
 * surface_premultiply — convert all pixels in-place from straight alpha
 * to premultiplied alpha (r*=a/255, g*=a/255, b*=a/255).
 * Sets s->premult = 1.  No-op if already premultiplied.
 */
void surface_premultiply(surface_t *s);

/*
 * surface_mark_dirty — mark the whole surface dirty.
 */
static inline void surface_mark_dirty(surface_t *s)
{
    if (!s) return;
    s->dirty      = 1;
    s->dirty_full = 1;
}

/*
 * surface_mark_dirty_rect — mark a sub-rect dirty.
 * Expands the existing dirty rect via union.
 */
void surface_mark_dirty_rect(surface_t *s, int rx, int ry, int rw, int rh);

/* ── Table access (used by compositor only) ───────────────────────────────── */
surface_t **surface_get_table(void);
int         surface_get_count(void);

#endif /* SURFACE_H */
