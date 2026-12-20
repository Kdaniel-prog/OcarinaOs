/* distribution/desktop/wayland_compositor/compositor.h — shared state of the Wayland compositor (docs/desktop/compositor.md). */
#pragma once
#include <pixman.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <xkbcommon/xkbcommon.h>
#include "icon.h"

typedef struct compositor compositor_t;
typedef struct surface surface_t;
typedef struct window window_t;
typedef struct layer_surface layer_surface_t;

typedef struct {
    double x, y;
} position_t;

typedef struct {
    int32_t x, y, width, height;
} box_t;

/* Double-buffered state of a wl_surface: requests change it, wl_surface.commit applies it. */
typedef struct {
    struct wl_resource *buffer;            /* NULL after attach(NULL) */
    int                 buffer_attached;
    int32_t             offset_x, offset_y;
    pixman_region32_t   damage;            /* surface coordinates */
    struct wl_list      frame_callbacks;   /* wl_callback resources */
    pixman_region32_t   input;
    int                 input_changed;
    int                 input_everywhere;  /* set_input_region(NULL) */
} surface_state_t;

struct surface {
    struct wl_resource *resource;
    compositor_t       *compositor;
    surface_state_t     pending;
    struct wl_resource *buffer;            /* committed wl_shm buffer, released when replaced */
    struct wl_listener  buffer_destroy_listener;
    int32_t             width, height;
    pixman_region32_t   input;             /* where the pointer reaches it, unless input_everywhere */
    int                 input_everywhere;
    window_t           *window;            /* the xdg_toplevel role, or NULL */
    layer_surface_t    *layer;             /* the zwlr_layer_surface_v1 role, or NULL */
    int                 is_cursor;         /* the wl_pointer.set_cursor role */
};

typedef enum {
    WINDOW_NORMAL,
    WINDOW_MAXIMIZED,
    WINDOW_SNAPPED_LEFT,
    WINDOW_SNAPPED_RIGHT,
} window_placement_t;

#define WINDOW_TEXT_CAPACITY 128

struct window {
    struct wl_list      link;              /* compositor.windows, topmost first */
    surface_t          *surface;
    struct wl_resource *xdg_surface;
    struct wl_resource *toplevel;
    int32_t             x, y;              /* surface origin on the screen */
    int                 mapped;
    int                 minimized;         /* mapped but hidden until the taskbar or Alt+Tab brings it back */
    int                 configured;        /* the first configure was sent */
    int                 activated;         /* the last configure said ACTIVATED */
    int                 fullscreen;        /* covers the output at 0,0 */
    window_placement_t  placement;
    box_t               restore;           /* position and size before it was maximized or snapped */
    int32_t             request_width, request_height;   /* the size the next configure asks for, 0: the client's choice */
    box_t               target;            /* where the window goes once it commits the configure that carried target_serial */
    uint32_t            target_serial;     /* 0: no move waiting */
    uint32_t            acked_serial;
    int                 resizing;          /* an interactive resize is running: edges keep the opposite side still */
    uint32_t            resize_edges;
    box_t               resize_start;
    char                title[WINDOW_TEXT_CAPACITY];
    char                app_id[WINDOW_TEXT_CAPACITY];
    struct wl_list      handles;           /* zwlr_foreign_toplevel_handle_v1 resources */
};

/* Double-buffered state of a layer surface (zwlr_layer_surface_v1). */
typedef struct {
    uint32_t layer;
    uint32_t anchor;
    int32_t  exclusive_zone;
    int32_t  margin_top, margin_right, margin_bottom, margin_left;
    uint32_t keyboard_interactivity;
    uint32_t width, height;                /* 0: stretched between the anchored edges */
} layer_state_t;

#define LAYER_COUNT          4             /* background, bottom, top, overlay */
#define LAYER_NAMESPACE      32

struct layer_surface {
    struct wl_list      link;              /* compositor.layers[current.layer] */
    surface_t          *surface;
    struct wl_resource *resource;
    layer_state_t       pending, current;
    char                name_space[LAYER_NAMESPACE];   /* "taskbar", "desktop" */
    box_t               box;               /* where it is on the screen after the last arrangement */
    int                 initialized;       /* the initial commit came: it takes part in the arrangement */
    int32_t             sent_width, sent_height;   /* the size of the last configure, -1: none since the initial commit */
    int                 mapped;
};

#define KEYBOARD_LAYOUT_LIMIT 2           /* the layout and an optional second one (Win+Space) */
#define KEYBOARD_LAYOUT_NAME  48          /* "hu-101_qwerty_comma_dead" */

/* One keymap of /etc/ocarina/keyboard.conf, compiled at build time (docs/desktop/compositor.md#keyboard-layouts). */
typedef struct {
    char               name[KEYBOARD_LAYOUT_NAME];   /* "<layout>" or "<layout>-<variant>" */
    struct xkb_keymap *keymap;
    int                file;              /* sealed memfd sent with wl_keyboard.keymap */
    uint32_t           size;
} keyboard_layout_t;

typedef enum {
    GRAB_NONE,
    GRAB_MOVE,                             /* xdg_toplevel.move: the window follows the pointer, edges snap */
    GRAB_RESIZE,                           /* xdg_toplevel.resize */
} grab_kind_t;

typedef struct {
    struct wl_list       pointers, keyboards;   /* wl_pointer and wl_keyboard resources of every client */
    double               pointer_x, pointer_y;
    surface_t           *pointer_focus;
    surface_t           *keyboard_focus;
    surface_t           *cursor_surface;   /* NULL = the default arrow, or no cursor when cursor_hidden */
    int                  cursor_hidden;
    int32_t              cursor_hotspot_x, cursor_hotspot_y;
    grab_kind_t          grab;
    window_t            *grab_window;
    position_t           grab_start;       /* the pointer when the grab began */
    window_placement_t   snap_preview;     /* the placement a move would end in, WINDOW_NORMAL: none */
    uint32_t             buttons_down;
    struct xkb_context  *xkb_context;
    struct xkb_state    *xkb_state;        /* of the active layout */
    keyboard_layout_t    layouts[KEYBOARD_LAYOUT_LIMIT];
    int                  layout_count;
    int                  active_layout;
    uint32_t             swallowed_key;    /* the Space of Win+Space: its release does not reach the client either */
    uint32_t             logo_key;         /* the Windows key held with no other key yet, 0: none */
} seat_t;

#define WINDOW_SWITCHER_LIMIT 16

/* Alt+Tab: the windows as thumbnails while Alt is held (window_switcher/window_switcher.c). */
typedef struct {
    int       open;
    int       selected;
    int       count;
    window_t *windows[WINDOW_SWITCHER_LIMIT];
    box_t     panel;
} window_switcher_t;

/* A display device under the shared renderer (output/output.c): /dev/fb0, or KMS on /dev/dri/card0. */
typedef struct {
    const char *name;                      /* the device in the "[wayland] output" line */
    /* The image the frame is drawn into; damage grows by what that image missed. NULL: nothing can be shown now. */
    pixman_image_t *(*frame_begin)(compositor_t *compositor, pixman_region32_t *damage);
    /* Shows the frame drawn over damage; the backend calls output_presented() once it is on the screen. */
    void (*present)(compositor_t *compositor, pixman_region32_t *damage);
    /* The pointer moved, or its image changed too; returns 1 when a hardware cursor shows it. NULL: never. */
    int  (*cursor_update)(compositor_t *compositor, int image_changed);
} output_backend_t;

#define OUTPUT_DEFAULT_REFRESH_MILLIHERTZ 60000

typedef struct {
    const output_backend_t *backend;
    uint32_t           width, height;
    int32_t            refresh_millihertz;
    pixman_image_t    *screen;             /* the image the current frame is drawn into (the backend's frame_begin) */
    pixman_region32_t  damage;             /* screen coordinates, repainted on the next idle */
    int                repaint_scheduled;
    int                presenting;         /* a frame is on its way to the screen: new damage waits for output_presented() */
    int                hardware_cursor;    /* the backend shows the pointer, so frames leave it out */
    uint32_t           frames_presented;   /* logged on SIGUSR1 */
    struct wl_event_source *frame_timer;   /* a refresh without a flip event: frame callbacks, or the fbdev frame */
    struct wl_list     resources;          /* bound wl_output resources, told about a new mode */
    box_t              usable;             /* the screen less the layer surfaces' exclusive zones (the taskbar) */
} output_t;

struct compositor {
    struct wl_display    *display;
    struct wl_event_loop *loop;
    output_t              output;
    seat_t                seat;
    struct wl_list        windows;
    struct wl_list        layers[LAYER_COUNT];
    struct wl_list        frame_callbacks; /* committed wl_callback resources waiting for a repaint */
    struct wl_list        toplevel_managers;   /* zwlr_foreign_toplevel_manager_v1 resources */
    window_switcher_t     switcher;
    icon_library_t       *icons;            /* Fluent icons: the pointer */
    pixman_image_t       *default_cursor;
};

/* main.c */
uint32_t compositor_time_milliseconds(void);

/* output/output.c */
int  output_initialize(compositor_t *compositor);
void output_schedule_repaint(compositor_t *compositor);
void output_damage_box(compositor_t *compositor, const box_t *box);
void output_damage_region(compositor_t *compositor, pixman_region32_t *region);
void output_damage_whole(compositor_t *compositor);
/* The pointer moved, or its image changed too: the backend's cursor plane follows, or the frame draws it. */
void output_cursor_update(compositor_t *compositor, int image_changed);
/* For the backends: report a shown frame, change the mode. */
void output_presented(compositor_t *compositor);
/* No flip event will come: the frame counts as shown one refresh later. */
void output_presented_after_refresh(compositor_t *compositor);
void output_resize(compositor_t *compositor, uint32_t width, uint32_t height);

/* output/framebuffer/framebuffer.c */
int framebuffer_output_initialize(compositor_t *compositor);

/* output/kms/kms.c: accept_firmware 0 leaves the firmware's display-only card to /dev/fb0 */
int kms_output_initialize(compositor_t *compositor, int accept_firmware);

/* surface.c */
int        surface_globals_initialize(compositor_t *compositor);
surface_t *surface_from_resource(struct wl_resource *resource);
void       surface_composite(surface_t *surface, pixman_image_t *destination, int32_t x, int32_t y);
int        surface_accepts_input(const surface_t *surface, position_t local);

/* scene.c: the stacking order of layers and windows, hit testing and composing */
surface_t *scene_surface_at(compositor_t *compositor, position_t screen, position_t *local);
void       scene_compose(compositor_t *compositor, pixman_image_t *screen);
/* The topmost window that is on the screen (mapped and not minimized), or NULL. */
window_t  *scene_top_window(compositor_t *compositor);

/* xdg_shell/xdg_shell.c */
int       xdg_shell_initialize(compositor_t *compositor);
void      window_surface_committed(window_t *window, pixman_region32_t *damage);
void      window_surface_destroyed(window_t *window);
/* Returns the configure's serial. */
uint32_t  window_send_configure(window_t *window, int activated);
void      window_damage(window_t *window);
void      window_raise(window_t *window);
int       window_visible(const window_t *window);

/* xdg_shell/window_state.c: maximize, minimize, snapping and interactive resize */
void window_set_placement(window_t *window, window_placement_t placement);
void window_set_minimized(window_t *window, int minimized);
/* Raises, restores and focuses the window (a taskbar click, Alt+Tab). */
void window_activate(window_t *window);
/* The size and position a placement gives on the usable area. */
box_t window_placement_box(compositor_t *compositor, window_placement_t placement);
/* The pointer moved during a resize grab: a configure with the new size. */
void window_resize_motion(window_t *window, position_t pointer, position_t start);
/* The usable area changed (the taskbar appeared): maximized and snapped windows follow it. */
void windows_usable_area_changed(compositor_t *compositor);
/* Fullscreen windows get the new output size. */
void windows_output_resized(compositor_t *compositor);

/* layer_shell/layer_shell.c */
int  layer_shell_initialize(compositor_t *compositor);
void layer_shell_output_resized(compositor_t *compositor);
void layer_surface_committed(layer_surface_t *layer, pixman_region32_t *damage);
void layer_surface_destroyed(layer_surface_t *layer);
/* The mapped layer surface with this namespace, or NULL. */
layer_surface_t *layer_surface_named(compositor_t *compositor, const char *name_space);
/* The topmost mapped top or overlay surface that asked for the keyboard exclusively, or NULL. */
layer_surface_t *layer_surface_exclusive(compositor_t *compositor);

/* foreign_toplevel/foreign_toplevel.c: the taskbar's list of windows (zwlr_foreign_toplevel_management_v1) */
int  foreign_toplevel_initialize(compositor_t *compositor);
void foreign_toplevel_window_mapped(window_t *window);
void foreign_toplevel_window_changed(window_t *window);
void foreign_toplevel_window_closed(window_t *window);

/* window_switcher/window_switcher.c */
/* Alt+Tab, Alt+Shift+Tab, Esc and the release of Alt while it is open; returns 1 when the key was used. */
int  window_switcher_key(compositor_t *compositor, uint32_t key, int pressed);
void window_switcher_draw(compositor_t *compositor, pixman_image_t *screen);
void window_switcher_window_gone(compositor_t *compositor, window_t *window);

/* keyboard_layout/keyboard_layout.c */
int  keyboard_layout_initialize(compositor_t *compositor);
/* Win+Space moves to the next layout; returns 1 when the key was used for that. */
int  keyboard_layout_key(compositor_t *compositor, uint32_t key, int pressed);
void keyboard_send_keymap(seat_t *seat, struct wl_resource *keyboard);
void keyboard_send_modifiers(seat_t *seat, struct wl_resource *keyboard, uint32_t serial);

/* seat.c */
int  seat_initialize(compositor_t *compositor);
void seat_surface_destroyed(compositor_t *compositor, surface_t *surface);
/* The surface left the screen (unmapped, minimized): drop its grabs and give the keyboard to the next one. */
void seat_surface_hidden(compositor_t *compositor, surface_t *surface);
void seat_focus_window(compositor_t *compositor, window_t *window);
/* Gives the keyboard to the surface, unless a layer surface holds it exclusively. */
void seat_focus_surface(compositor_t *compositor, surface_t *surface);
/* Hands the keyboard to the exclusive layer surface, or back to the top window when none is left. */
void seat_keyboard_exclusive_changed(compositor_t *compositor);
void seat_begin_grab(compositor_t *compositor, window_t *window, grab_kind_t grab);
void seat_cursor_committed(compositor_t *compositor);
/* Draws the pointer into the frame, unless it is hidden or a hardware cursor shows it. */
void seat_draw_cursor(compositor_t *compositor);
/* Where the pointer image lies on the screen (its hotspot at the pointer). */
box_t seat_cursor_box(compositor_t *compositor);
/* Draws the pointer image with its top-left corner at x, y (into a hardware cursor buffer, too). */
void seat_cursor_paint(compositor_t *compositor, pixman_image_t *destination, int32_t x, int32_t y);
/* The pointer stays on a smaller screen. */
void seat_output_resized(compositor_t *compositor);
/* Refreshes the pointer focus after the scene changed under a still pointer. */
void seat_pointer_refresh(compositor_t *compositor);
