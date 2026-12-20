/* distribution/desktop/wayland_compositor/output/kms/kms.h — the KMS output backend's shared state (docs/desktop/compositor.md#output). */
#pragma once
#include "compositor.h"
#include <drm/drm.h>
#include <drm/drm_mode.h>

#define KMS_PATH_SIZE          40                /* "/dev/dri/card" and any long */
#define KMS_BUFFER_COUNT       2                 /* the one on the screen, and a second one only while frames come back to back */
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
    uint32_t                 connector_id, connector_type, connector_type_id, crtc_id, crtc_index;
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
    char                    path[KMS_PATH_SIZE];          /* /dev/dri/cardN, the card chosen at start */
    char                    output_name[KMS_PATH_SIZE + sizeof(" (KMS)")];   /* "<path> (KMS)" for the [wayland] output line */
    int                     atomic;              /* DRM_CLIENT_CAP_ATOMIC accepted */
    int                     master;              /* we hold DRM master */
    int                     connected;           /* a display is connected and the pipe is set up */
    kms_pipe_t              pipe;
    uint32_t                mode_blob;           /* MODE_ID of the atomic modeset */
    kms_buffer_t            buffers[KMS_BUFFER_COUNT];   /* buffers[!front] exists only while frames flip (width 0: none) */
    int                     front;               /* the buffer on the screen */
    int                     drawn;               /* the buffer that holds the newest frame */
    uint32_t                last_frame_time;     /* compositor_time_milliseconds() of the last frame begun */
    int                     dirty_not_needed;    /* DIRTYFB says the driver scans the buffer out directly */
    kms_cursor_t            cursor;
    int                     modeset_needed;      /* the next frame sets the mode (start, master regained, new display) */
    int                     frame_waiting;       /* buffers[drawn] holds a frame that is not committed yet */
    int                     cursor_dirty;        /* the cursor plane changed since the last commit */
    int                     commit_in_flight;    /* a nonblocking commit waits for its flip event */
    int                     frame_in_flight;     /* ... and it carries a frame */
    struct wl_event_source *back_release_timer;  /* gives the second buffer back once frames stop */
} kms_device_t;

/* kms.c */
int64_t kms_ioctl(int card, unsigned long request, void *argument);
uint64_t kms_capability(int card, uint64_t which, uint64_t fallback);
/* Lost DRM master: frames wait until kms_master_regain() succeeds on a frame to show or a DRM uevent. */
void    kms_master_lost(kms_device_t *device);
int     kms_master_regain(kms_device_t *device);
/* The wl_output refresh rate follows the pipe's mode. */
void    kms_output_mode_apply(kms_device_t *device);

/* kms_probe.c: a connected connector (the built-in panel first), its preferred mode, a CRTC and (atomic) its planes and properties */
int  kms_pipe_choose(int card, int atomic, kms_pipe_t *pipe);
int  kms_pipe_is_internal(const kms_pipe_t *pipe);

/* kms_card.c: of all /dev/dri/card*, the one whose connector has the display; sets card, path, atomic and pipe */
int  kms_card_choose(kms_device_t *device, int accept_firmware);

/* kms_buffer.c */
int  kms_buffer_create(int card, kms_buffer_t *buffer, uint32_t format);
void kms_buffer_destroy(int card, kms_buffer_t *buffer);
/* The scanout buffer of the pipe's mode, everything in it stale; the second one comes from kms_frame.c. */
int  kms_buffers_create(kms_device_t *device);
void kms_buffers_destroy(kms_device_t *device);

/* kms_frame.c: which buffer a frame is drawn into, and how it reaches the screen */
int             kms_frame_initialize(kms_device_t *device);
pixman_image_t *kms_frame_begin(compositor_t *compositor, pixman_region32_t *damage);
void            kms_present(compositor_t *compositor, pixman_region32_t *damage);

/* kms_commit.c */
int  kms_cursor_update(compositor_t *compositor, int image_changed);
/* Commits whatever waits (a frame, the cursor) unless a commit is in flight. */
void kms_commit_next(kms_device_t *device);
void kms_flip_completed(kms_device_t *device);

/* kms_hotplug.c */
int  kms_hotplug_initialize(kms_device_t *device);
/* Display set up again: the whole screen is redrawn and the next frame sets the mode. */
void kms_display_restart(kms_device_t *device);

extern kms_device_t kms_device;
