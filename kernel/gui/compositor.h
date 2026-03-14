/*
 * kernel/gui/compositor.h — OcarinaOs RGBA compositor  (P3-P6)
 *
 * Each window / widget owns a compositor_surface_t that holds a BGRA
 * pixel buffer.  compositor_flush() iterates all visible surfaces in
 * z-order, alpha-blends them into the framebuffer, then (if VirtIO-GPU
 * is active) issues a TRANSFER_TO_HOST_2D + RESOURCE_FLUSH so the host
 * display updates without any separate memcpy.
 *
 * Phase map:
 *   P3 — this file + compositor.c (surface create/blit/flush, CPU path)
 *   P4 — widgets gain a surface pointer; mark_dirty / selective redraw
 *   P5 — wm_window_t gains a surface; drag/resize touch only the surface
 *   P6 — compositor_flush() calls virtio_gpu_flush() when driver active
 */

#ifndef COMPOSITOR_H
#define COMPOSITOR_H

#include <stdint.h>

/* ── Surface ──────────────────────────────────────────────────────────────── */

typedef struct {
    uint32_t *pixels;   /* BGRA 32-bit, width × height, row-major           */
    int x, y;           /* position in screen coordinates                    */
    int w, h;           /* dimensions in pixels                              */
    int z;              /* paint order — higher z drawn on top               */
    int visible;        /* 0 = skip during flush                             */
    int dirty;          /* set by widget/wm code; cleared after blit        */
} compositor_surface_t;

/* ── Lifecycle ────────────────────────────────────────────────────────────── */

/*
 * compositor_init — must be called once before any other compositor call.
 * Registers the framebuffer dimensions; resets the surface table.
 */
void compositor_init(void);

/*
 * compositor_create_surface — allocate a pixel buffer and register the
 * surface for compositing.  Returns NULL on OOM or if the surface table
 * is full (COMPOSITOR_MAX_SURFACES).
 *
 * The pixel buffer is zero-initialised (fully transparent black).
 */
compositor_surface_t *compositor_create_surface(int x, int y, int w, int h, int z);

/*
 * compositor_destroy_surface — free pixel buffer and remove from table.
 */
void compositor_destroy_surface(compositor_surface_t *s);

/* ── Drawing helpers ──────────────────────────────────────────────────────── */

/*
 * compositor_fill — fill a rectangle inside a surface with a solid BGRA colour.
 * Coordinates are relative to the surface origin.  Clipped to surface bounds.
 */
void compositor_fill(compositor_surface_t *s,
                     int rx, int ry, int rw, int rh,
                     uint32_t bgra);

/*
 * compositor_mark_dirty — set s->dirty = 1.
 * Widgets and wm code call this whenever they update pixels.
 */
static inline void compositor_mark_dirty(compositor_surface_t *s)
{ if (s) s->dirty = 1; }

/* ── Flush ────────────────────────────────────────────────────────────────── */

/*
 * compositor_flush — composite all visible surfaces onto the framebuffer
 * in ascending z-order, then push to display.
 *
 * CPU path  : Porter-Duff "over" alpha blend → write to linear framebuffer.
 * VirtIO path : same blit, then virtio_gpu_flush(0, 0, width, height).
 *
 * Only surfaces with dirty=1 are re-blended; the rest are skipped.
 * After blending a dirty surface, dirty is cleared.
 *
 * Call this once per event-loop iteration, after all widget/wm redraws.
 */
void compositor_flush(void);

/* ── Tunable ──────────────────────────────────────────────────────────────── */
#define COMPOSITOR_MAX_SURFACES  128

#endif /* COMPOSITOR_H */
