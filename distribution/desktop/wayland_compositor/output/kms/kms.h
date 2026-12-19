/* distribution/desktop/wayland_compositor/output/kms/kms.h — the KMS output backend's shared state (docs/desktop/compositor.md#output). */
#pragma once
#include "compositor.h"
#include <drm/drm.h>
#include <drm/drm_mode.h>

#define KMS_CARD_PATH          "/dev/dri/card0"
#define KMS_BUFFER_COUNT       2                 /* front and back: one is scanned out while the other is drawn */
#define KMS_CONNECTOR_CONNECTED 1                /* Linux connector_status_connected */

typedef struct {
    uint32_t          handle, framebuffer_id, width, height, pitch;
    uint64_t          size;
    void             *pixels;                    /* the dumb buffer's mapping */
    pixman_image_t   *image;                     /* wraps the mapping */
    pixman_region32_t stale;                     /* where it differs from the screen image */
} kms_buffer_t;

/* Atomic property ids of a plane, 0 where the driver has none. */
typedef struct {
    uint32_t framebuffer, crtc, source_x, source_y, source_width, source_height;
    uint32_t crtc_x, crtc_y, crtc_width, crtc_height, hotspot_x, hotspot_y;
} kms_plane_properties_t;

typedef struct {
    uint32_t               id;                   /* 0: none */
    kms_plane_properties_t properties;
} kms_plane_t;

/* The display path: connector, its mode, the CRTC that drives it and that CRTC's planes. */
typedef struct {
    uint32_t                 connector_id, crtc_id, crtc_index;
    struct drm_mode_modeinfo mode;
    uint32_t                 connector_crtc_property, crtc_mode_property, crtc_active_property;
    kms_plane_t              primary, cursor;
} kms_pipe_t;

typedef struct {
    kms_buffer_t buffers[KMS_BUFFER_COUNT];      /* ARGB8888 of DRM_CAP_CURSOR_WIDTH x HEIGHT, used by turns: a new framebuffer makes the driver take the image */
    int          shown;                          /* the buffer on the plane */
    int          supported;                      /* a cursor plane, or legacy cursor ioctls that work */
    int          legacy;                         /* MODE_CURSOR2 instead of a cursor plane */
    int          visible;
    int          image_dirty;                    /* the pointer image changed since it was last drawn into a buffer */
    int32_t      x, y, hotspot_x, hotspot_y;
} kms_cursor_t;

typedef struct {
    compositor_t           *compositor;
    int                     card;
    int                     atomic;              /* DRM_CLIENT_CAP_ATOMIC accepted */
    int                     master;              /* we hold DRM master */
    int                     connected;           /* a display is connected and the pipe is set up */
    kms_pipe_t              pipe;
    uint32_t                mode_blob;           /* MODE_ID of the atomic modeset */
    kms_buffer_t            buffers[KMS_BUFFER_COUNT];
    int                     front;               /* the buffer on the screen */
    kms_cursor_t            cursor;
    int                     modeset_needed;      /* the next frame sets the mode (start, master regained, new display) */
    int                     frame_waiting;       /* the back buffer holds a frame that is not committed yet */
    int                     cursor_dirty;        /* the cursor plane changed since the last commit */
    int                     commit_in_flight;    /* a nonblocking commit waits for its flip event */
    int                     frame_in_flight;     /* ... and it carries a frame */
    struct wl_event_source *master_timer;
} kms_device_t;

/* kms.c */
int64_t kms_ioctl(int card, unsigned long request, void *argument);
/* Lost or not yet held DRM master: frames wait, SET_MASTER is retried. */
void    kms_master_lost(kms_device_t *device);
/* The wl_output refresh rate follows the pipe's mode. */
void    kms_output_mode_apply(kms_device_t *device);

/* kms_probe.c: the first connected connector, its preferred mode, a CRTC and (atomic) its planes and properties */
int  kms_pipe_choose(const kms_device_t *device, kms_pipe_t *pipe);

/* kms_buffer.c */
int  kms_buffer_create(int card, kms_buffer_t *buffer, uint32_t format);
void kms_buffer_destroy(int card, kms_buffer_t *buffer);
/* The two scanout buffers of the pipe's mode, everything in them stale. */
int  kms_buffers_create(kms_device_t *device);
void kms_buffers_destroy(kms_device_t *device);

/* kms_commit.c */
void kms_present(compositor_t *compositor, pixman_region32_t *damage);
int  kms_cursor_update(compositor_t *compositor, int image_changed);
/* Commits whatever waits (a frame, the cursor) unless a commit is in flight. */
void kms_commit_next(kms_device_t *device);
void kms_flip_completed(kms_device_t *device);

/* kms_hotplug.c */
int  kms_hotplug_initialize(kms_device_t *device);
/* Display set up again: the whole screen is redrawn and the next frame sets the mode. */
void kms_display_restart(kms_device_t *device);

extern kms_device_t kms_device;
