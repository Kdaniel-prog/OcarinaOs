/* distribution/desktop/toolkit/toolkit_private.h — the toolkit's internal state, shared by its source files. */
#pragma once
#include "toolkit.h"
#include "icon.h"
#include <pixman.h>
#include <stddef.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#define TOOLKIT_BUFFER_COUNT 2
#define TOOLKIT_FONT_PATH    "/usr/share/fonts/inter/InterVariable.ttf"

typedef struct toolkit_text_engine toolkit_text_engine_t;

/* A file image maps its pixels (mapping, size); a created one owns them (mapping NULL). */
struct toolkit_image {
    void           *mapping;          /* the mapped file of toolkit_image_open, NULL otherwise */
    size_t          size;
    uint32_t       *memory;           /* the pixels of a loaded photo, NULL otherwise */
    pixman_image_t *pixels;
    pixman_image_t *circle;           /* toolkit_draw_image_round's mask, kept for the last size */
};

typedef struct {
    struct wl_buffer *buffer;
    pixman_image_t   *image;
    int               busy;          /* the compositor still reads it */
} toolkit_buffer_t;

struct toolkit_canvas {
    pixman_image_t   *image;
    float             scale;
    float             width, height;   /* logical pixels */
    toolkit_window_t *window;
    toolkit_rectangle_t clip;          /* hit regions are cut to it while clipped is set */
    int               clipped;
};

typedef struct {
    struct wl_shm_pool *pool;
    uint8_t            *memory;
    size_t              size;
    int                 width, height;   /* device pixels of each buffer */
    toolkit_buffer_t    buffers[TOOLKIT_BUFFER_COUNT];
} toolkit_buffers_t;

typedef struct {
    struct xkb_context *context;
    struct xkb_keymap  *keymap;
    struct xkb_state   *state;
    struct wl_pointer  *pointer;
    struct wl_keyboard *keyboard;
    float               pointer_x, pointer_y;   /* logical pixels */
    int                 repeat_timer;           /* timerfd, -1 until the keyboard arrives */
    int                 repeat_delay, repeat_rate;   /* milliseconds, keys per second */
    uint32_t            repeat_key;             /* evdev code + 8 of the held key, 0: none */
    uint32_t            last_key;               /* evdev code of the key pressed last */
} toolkit_input_t;

#define TOOLKIT_REGION_LIMIT  128
#define TOOLKIT_PENDING_TEXT  64
#define TOOLKIT_NO_REGION     (-1)
#define TOOLKIT_SPOKEN_NAME   128

typedef struct {
    toolkit_rectangle_t area;           /* cut to the clip */
    uint32_t            flags;
    int                 scrollable;
    int                 group;
} toolkit_recorded_region_t;

/* Region indices refer to the last frame's draw order; a stable layout keeps them valid for the next frame. */
typedef struct {
    toolkit_recorded_region_t regions[TOOLKIT_REGION_LIMIT];
    int   region_count, recording_count;
    int   hovered, pressed, focused, activated, scroll_target;
    int   focus_visible;
    int   activation_used;                      /* a widget reacted, so the frame is drawn again */
    int   focus_requested;                      /* toolkit_focus_next: the next focusable region of this frame takes the focus */
    char  pending_text[TOOLKIT_PENDING_TEXT];
    int   pending_text_length, pending_backspace;
    float pending_scroll;
    int   pending_step;                         /* arrow key for the focused adjustable region */
    int   first_focus_open;                     /* toolkit_focus_reset ran and no region took the focus yet */
    int   focus_moved;                          /* the keyboard moved the focus: read it and scroll it into view */
    int   read_after_activation;                /* Enter or Space changed the focused widget: read its new state */
    int   moved_area_frames;                    /* frames left in which toolkit_focus_moved_area offers moved_area */
    toolkit_rectangle_t moved_area;
    char  spoken_name[TOOLKIT_SPOKEN_NAME];     /* the focused region's name, sent to the voice service at frame end */
    toolkit_next_t next;                        /* toolkit_next options for the next region; its name points at next_name */
    char  next_name[TOOLKIT_SPOKEN_NAME];
} toolkit_interaction_t;

/* The open dropdown: its list is drawn after the page, so it lies on top and takes the input (dropdown.c). */
typedef struct {
    int                     owner;           /* region index of the open dropdown, TOOLKIT_NO_REGION: closed */
    int                     owner_drawn;     /* the owner was drawn in this frame */
    int                     changed;         /* region index of a dropdown whose choice changed, reported in the next frame */
    int                     highlighted;     /* the option the arrow keys are on */
    int                     reveal;          /* scroll the highlighted option into view on the next frame */
    float                   scroll;
    float                   row_height;      /* measured once per opening, 0: not yet */
    toolkit_rectangle_t     anchor;
    const toolkit_option_t *options;
    int                     count;
    int                    *selected;
} toolkit_dropdown_state_t;

#define TOOLKIT_CORNER_CACHE_SIZE 32
#define TOOLKIT_WALLPAPER_CACHE   2   /* the screen and one preview (setup's text size page) */
#define TOOLKIT_VARIANT_CAPACITY  16   /* bytes of a language or variant name */

typedef struct {
    int    socket;                     /* -1 until the first request */
    char   language[TOOLKIT_VARIANT_CAPACITY];
    char   variant[TOOLKIT_VARIANT_CAPACITY];
    float  speed;
    int    read_focus;
} toolkit_speech_client_t;

typedef struct {
    int             radius, stroke;   /* device pixels */
    pixman_image_t *mask;
} toolkit_corner_mask_t;

struct toolkit_window {
    struct wl_display        *display;
    struct wl_registry       *registry;
    struct wl_compositor     *compositor;
    struct wl_shm            *shm;
    struct xdg_wm_base       *wm_base;
    struct wl_seat           *seat;
    struct wl_surface        *surface;
    struct xdg_surface       *xdg_surface;
    struct xdg_toplevel      *toplevel;
    struct wl_callback       *frame_callback;   /* set while the compositor has not shown the last frame */
    toolkit_window_options_t  options;
    toolkit_buffers_t         buffers;
    toolkit_input_t           input;
    toolkit_interaction_t     interaction;
    toolkit_dropdown_state_t  dropdown;
    icon_library_t           *icons;
    toolkit_corner_mask_t     corner_masks[TOOLKIT_CORNER_CACHE_SIZE];
    toolkit_text_engine_t    *text;
    pixman_image_t           *wallpapers[TOOLKIT_WALLPAPER_CACHE];   /* rendered once per size by toolkit_draw_wallpaper, newest first */
    toolkit_source_t          sources[TOOLKIT_SOURCE_LIMIT];
    int                       source_count;
    toolkit_speech_client_t   speech;
    int                       high_contrast;
    float                     scale;            /* options.scale, lowered when the screen is too narrow */
    int                       configured;
    int                       width, height;     /* surface pixels from the last configure */
    int                       redraw_requested;
    int                       redraw_timer;      /* timerfd behind toolkit_redraw_after, -1 until first asked for */
    int                       redraw_after;      /* the shortest delay asked for in the frame being drawn, -1: none */
    int                       closed;
};

int  toolkit_input_initialize(toolkit_window_t *window);
void toolkit_input_repeat(toolkit_window_t *window);
void toolkit_interaction_reset(toolkit_interaction_t *interaction);
void toolkit_interaction_frame_begin(toolkit_interaction_t *interaction);
void toolkit_interaction_frame_end(toolkit_window_t *window);
void toolkit_interaction_pointer_move(toolkit_window_t *window, float x, float y);
void toolkit_interaction_pointer_button(toolkit_window_t *window, int pressed);
void toolkit_interaction_scroll(toolkit_window_t *window, float delta);
void toolkit_interaction_key(toolkit_window_t *window, const toolkit_key_t *key, const char *text);
int  toolkit_region_last_has_focus(const toolkit_canvas_t *canvas);
/* Takes the toolkit_next options of the widget being drawn (they apply once); copy what is needed before the next call. */
toolkit_next_t toolkit_next_take(toolkit_canvas_t *canvas);
toolkit_rectangle_t toolkit_rectangle_intersection(const toolkit_rectangle_t *first, const toolkit_rectangle_t *second);

typedef struct {
    toolkit_rectangle_t area;
    int                 clipped;
} toolkit_clip_t;

/* window.c: narrows the clip to the area for a widget's content (inside a scrolled page's clip); returns the clip to restore. */
toolkit_clip_t toolkit_clip_narrow(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area);
void toolkit_clip_restore(toolkit_canvas_t *canvas, const toolkit_clip_t *saved);
/* toolkit_region with the widget's own read-aloud name (NULL: none) and first-focus choice. */
uint32_t toolkit_region_with(toolkit_canvas_t *canvas, const toolkit_region_t *region, const char *name, int first_focus);
void toolkit_speech_focus_send(toolkit_window_t *window);
/* The colour a draw call uses: itself, or its high-contrast replacement (draw.c). */
toolkit_color_t toolkit_fill_color(const toolkit_canvas_t *canvas, toolkit_color_t color);
toolkit_color_t toolkit_stroke_color(const toolkit_canvas_t *canvas, toolkit_color_t color);
toolkit_color_t toolkit_text_color(const toolkit_canvas_t *canvas, toolkit_color_t color);
void toolkit_dropdown_close(toolkit_window_t *window);
void toolkit_dropdown_list_draw(toolkit_canvas_t *canvas);
int  toolkit_dropdown_key(toolkit_window_t *window, const toolkit_key_t *key);
toolkit_text_engine_t *toolkit_text_engine_open(const char *path);
int  toolkit_buffers_resize(toolkit_window_t *window, int width, int height);
toolkit_buffer_t *toolkit_buffers_free_one(toolkit_window_t *window);
void toolkit_buffers_release(toolkit_buffers_t *buffers);
pixman_color_t toolkit_pixman_color(toolkit_color_t color);
/* toolkit_draw_box with the straight edges of the stroke dashed, like CSS border-style: dashed. */
void toolkit_draw_dashed_box(toolkit_canvas_t *canvas, const toolkit_box_t *box);
