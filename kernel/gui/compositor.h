/*
 * kernel/gui/compositor.h — OcarinaOs RGBA compositor  (P3)
 *
 * Composites all visible surface_t objects onto the linear framebuffer
 * in ascending z-order, then flushes to display via VirtIO-GPU.
 *
 * Surfaces are managed by surface.c — compositor.c only reads them.
 * Widgets / WM code call surface_fill() / surface_mark_dirty() then
 * compositor_flush() once per event-loop tick.
 *
 * Dirty-rect optimisation:
 *   Each surface carries a dirty sub-rect (dx,dy,dw,dh).  The compositor
 *   unions all dirty surface screen-rects into one bounding box and passes
 *   that to virtio_gpu_flush() instead of always flushing the full screen.
 */

#ifndef COMPOSITOR_H
#define COMPOSITOR_H

#include "surface.h"
#include <stdint.h>

/*
 * compositor_init — call once after fb_init() and virtio_gpu_init().
 * Caches screen dimensions; resets internal state.
 */
void compositor_init(void);

/*
 * compositor_flush — composite all visible surfaces onto the framebuffer,
 * then push the dirty bounding box to the display.
 *
 * CPU path  : Porter-Duff "over" into the linear GOP framebuffer.
 * VirtIO path: virtio_gpu_flush(dirty_union_rect) after blending.
 *
 * Call once per event-loop iteration after all widget/wm redraws.
 * If nothing is dirty, the VirtIO flush is skipped entirely.
 */
void compositor_flush(void);

/*
 * compositor_flush_full — force a full-screen composite + flush.
 * Use after mode changes or initial desktop draw.
 */
void compositor_flush_full(void);

/*
 * compositor_get_surface_at — hit-test: return the topmost visible
 * surface whose bounding rect contains (x, y), or NULL.
 * Used by the window manager for mouse routing.
 */
surface_t *compositor_get_surface_at(int x, int y);

/*
 * compositor_set_fps_cap — set max frames per second (0 = uncapped).
 * Default: 60 fps.  compositor_flush() returns early if fewer than
 * (100 / fps) PIT ticks have elapsed since the last flush.
 * compositor_flush_full() always flushes regardless of the cap.
 */
void compositor_set_fps_cap(int fps);

#endif /* COMPOSITOR_H */