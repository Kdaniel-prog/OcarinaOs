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

typedef struct {
    double x, y;
} position_t;

/* Double-buffered state of a wl_surface: requests change it, wl_surface.commit applies it. */
typedef struct {
    struct wl_resource *buffer;            /* NULL after attach(NULL) */
    int                 buffer_attached;
    int32_t             offset_x, offset_y;
    pixman_region32_t   damage;            /* surface coordinates */
    struct wl_list      frame_callbacks;   /* wl_callback resources */
} surface_state_t;

struct surface {
    struct wl_resource *resource;
    compositor_t       *compositor;
    surface_state_t     pending;
    struct wl_resource *buffer;            /* committed wl_shm buffer, released when replaced */
    struct wl_listener  buffer_destroy_listener;
    int32_t             width, height;
    window_t           *window;            /* the xdg_toplevel role, or NULL */
    int                 is_cursor;         /* the wl_pointer.set_cursor role */
};

struct window {
    struct wl_list      link;              /* compositor.windows, topmost first */
    surface_t          *surface;
    struct wl_resource *xdg_surface;
    struct wl_resource *toplevel;
    int32_t             x, y;              /* surface origin on the screen */
    int                 mapped;
    int                 configured;        /* the first configure was sent */
    int                 activated;         /* the last configure said ACTIVATED */
    int                 fullscreen;        /* covers the output at 0,0 */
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

typedef struct {
    struct wl_list       pointers, keyboards;   /* wl_pointer and wl_keyboard resources of every client */
    double               pointer_x, pointer_y;
    surface_t           *pointer_focus;
    surface_t           *keyboard_focus;
    surface_t           *cursor_surface;   /* NULL = the default arrow, or no cursor when cursor_hidden */
    int                  cursor_hidden;
    int32_t              cursor_hotspot_x, cursor_hotspot_y;
    window_t            *moving_window;    /* xdg_toplevel.move in progress */
    uint32_t             buttons_down;
    struct xkb_context  *xkb_context;
    struct xkb_state    *xkb_state;        /* of the active layout */
    keyboard_layout_t    layouts[KEYBOARD_LAYOUT_LIMIT];
    int                  layout_count;
    int                  active_layout;
    uint32_t             swallowed_key;    /* the Space of Win+Space: its release does not reach the client either */
} seat_t;

typedef struct {
    uint32_t          *framebuffer;        /* /dev/fb0 mapping */
    uint32_t           width, height, stride_bytes;
    pixman_image_t    *screen;             /* shadow image the frame is composed in */
    pixman_image_t    *scanout;            /* wraps the framebuffer */
    pixman_region32_t  damage;             /* screen coordinates, repainted on the next idle */
    int                repaint_scheduled;
    struct wl_event_source *frame_timer;   /* frame callbacks fire one refresh after a repaint */
} output_t;

struct compositor {
    struct wl_display    *display;
    struct wl_event_loop *loop;
    output_t              output;
    seat_t                seat;
    struct wl_list        windows;
    struct wl_list        frame_callbacks; /* committed wl_callback resources waiting for a repaint */
    icon_library_t       *icons;            /* Fluent icons: the pointer */
    pixman_image_t       *default_cursor;
};

/* main.c */
uint32_t compositor_time_milliseconds(void);

/* output.c */
int  output_initialize(compositor_t *compositor);
void output_schedule_repaint(compositor_t *compositor);
void output_damage_rectangle(compositor_t *compositor, const pixman_box32_t *box);
void output_damage_region(compositor_t *compositor, pixman_region32_t *region);
void output_damage_whole(compositor_t *compositor);

/* surface.c */
int        surface_globals_initialize(compositor_t *compositor);
surface_t *surface_from_resource(struct wl_resource *resource);
void       surface_composite(surface_t *surface, pixman_image_t *destination, int32_t x, int32_t y);

/* xdg_shell.c */
int       xdg_shell_initialize(compositor_t *compositor);
void      window_surface_committed(window_t *window, pixman_region32_t *damage);
void      window_surface_destroyed(window_t *window);
void      window_send_configure(window_t *window, int activated);
void      window_damage(window_t *window);
void      window_raise(window_t *window);
window_t *window_at(compositor_t *compositor, position_t screen, position_t *local);

/* keyboard_layout.c */
int  keyboard_layout_initialize(compositor_t *compositor);
/* Win+Space moves to the next layout; returns 1 when the key was used for that. */
int  keyboard_layout_key(compositor_t *compositor, uint32_t key, int pressed);
void keyboard_send_keymap(seat_t *seat, struct wl_resource *keyboard);
void keyboard_send_modifiers(seat_t *seat, struct wl_resource *keyboard, uint32_t serial);

/* seat.c */
int  seat_initialize(compositor_t *compositor);
void seat_surface_destroyed(compositor_t *compositor, surface_t *surface);
void seat_window_unmapped(compositor_t *compositor, window_t *window);
void seat_focus_window(compositor_t *compositor, window_t *window);
void seat_begin_move(compositor_t *compositor, window_t *window);
void seat_cursor_committed(compositor_t *compositor);
void seat_draw_cursor(compositor_t *compositor);
