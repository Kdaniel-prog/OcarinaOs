/* distribution/desktop/toolkit/toolkit.h — the Ocarina UI toolkit: Wayland window, shapes, text, icons, widgets (docs/desktop/compositor.md). */
#pragma once
#include <stdint.h>

/* Colours are 0xAARRGGBB with straight alpha; coordinates and sizes are logical pixels. */
typedef uint32_t toolkit_color_t;

/* The dark theme tokens of docs/design/mockups.css. */
#define TOOLKIT_COLOR_TEXT_PRIMARY    0xFFFFFFFFu
#define TOOLKIT_COLOR_TEXT_SECONDARY  0xFFC5C5C5u
#define TOOLKIT_COLOR_TEXT_TERTIARY   0xFF8F8F8Fu
#define TOOLKIT_COLOR_TEXT_ON_ACCENT  0xFF002A3Du
#define TOOLKIT_COLOR_ACCENT          0xFF4CC2FFu
#define TOOLKIT_COLOR_ACCENT_TINT     0x244CC2FFu
#define TOOLKIT_COLOR_CARD            0x0DFFFFFFu
#define TOOLKIT_COLOR_CARD_HOVER      0x14FFFFFFu
#define TOOLKIT_COLOR_STROKE_SUBTLE   0x14FFFFFFu
#define TOOLKIT_COLOR_STROKE_CONTROL  0x24FFFFFFu
#define TOOLKIT_COLOR_CONTROL         0x0FFFFFFFu
#define TOOLKIT_COLOR_CONTROL_HOVER   0x15FFFFFFu
#define TOOLKIT_COLOR_CONTROL_PRESSED 0x08FFFFFFu
#define TOOLKIT_COLOR_FIELD_FOCUSED   0x4D000000u

typedef struct {
    float x, y, width, height;
} toolkit_rectangle_t;

typedef enum {
    TOOLKIT_WEIGHT_REGULAR  = 400,
    TOOLKIT_WEIGHT_MEDIUM   = 500,
    TOOLKIT_WEIGHT_SEMIBOLD = 600,
    TOOLKIT_WEIGHT_BOLD     = 700,
} toolkit_weight_t;

typedef struct toolkit_window toolkit_window_t;
typedef struct toolkit_canvas toolkit_canvas_t;

/* ── Window ─────────────────────────────────────────────────────────────── */

typedef struct {
    uint32_t    keysym;                 /* XKB_KEY_* */
    int         control, alt, shift;
} toolkit_key_t;

typedef struct {
    void  (*draw)(toolkit_canvas_t *canvas, void *context);
    /* Keys the toolkit did not use (typing, Tab, Enter/Space on the focused widget); returns 1 if it used it. */
    int   (*key)(const toolkit_key_t *key, void *context);
    void  *context;
} toolkit_window_handlers_t;

typedef struct {
    const char               *title;
    float                     scale;        /* 1.0 Standard, 1.25 Large (default), 1.5 Extra large */
    int                       fullscreen;
    toolkit_window_handlers_t handlers;
} toolkit_window_options_t;

toolkit_window_t *toolkit_window_create(const toolkit_window_options_t *options);
/* Dispatches Wayland events and draws when something changed, until the window closes; 0 on a normal close. */
int  toolkit_window_run(toolkit_window_t *window);

/* ── Drawing (inside the draw handler) ──────────────────────────────────── */

float toolkit_canvas_width(const toolkit_canvas_t *canvas);
float toolkit_canvas_height(const toolkit_canvas_t *canvas);
/* Limits drawing to the area until the next call; NULL draws everywhere again. */
void  toolkit_canvas_clip(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area);

typedef struct {
    float           offset;             /* 0 at the start point or centre, 1 at the end point or edge */
    toolkit_color_t color;
} toolkit_gradient_stop_t;

typedef struct {
    toolkit_rectangle_t            area;
    int                            radial;
    float                          start_x, start_y;     /* fractions of the area: linear start, or the radial centre */
    float                          end_x, end_y;         /* linear only: the end point */
    float                          radius_x, radius_y;   /* radial only: an ellipse, as fractions of width and height */
    const toolkit_gradient_stop_t *stops;
    int                            stop_count;
} toolkit_gradient_t;

typedef struct {
    toolkit_rectangle_t       area;
    float                     radius;
    toolkit_color_t           fill;           /* 0: none */
    const toolkit_gradient_t *fill_gradient;  /* NULL, or painted inside the box instead of fill */
    toolkit_color_t           stroke;         /* 0: none */
    float                     stroke_width;
} toolkit_box_t;

void toolkit_draw_box(toolkit_canvas_t *canvas, const toolkit_box_t *box);
void toolkit_draw_gradient(toolkit_canvas_t *canvas, const toolkit_gradient_t *gradient);
/* Sets a linear gradient's start and end like CSS linear-gradient(<degrees>deg, ...) over its area. */
void toolkit_gradient_set_angle(toolkit_gradient_t *gradient, float degrees);

typedef struct {
    const char       *text;             /* UTF-8 */
    float             x, y;             /* top left of the first line */
    float             size;
    toolkit_weight_t  weight;
    toolkit_color_t   color;
    float             maximum_width;    /* wraps at spaces; 0: one line */
} toolkit_text_t;

/* Draws the text and returns the height it took. */
float toolkit_draw_text(toolkit_canvas_t *canvas, const toolkit_text_t *text);
/* Width of the widest line. */
float toolkit_text_width(toolkit_canvas_t *canvas, const toolkit_text_t *text);
float toolkit_text_height(toolkit_canvas_t *canvas, const toolkit_text_t *text);
float toolkit_text_line_height(toolkit_canvas_t *canvas, float size);

/* Text where "[Ctrl]" draws a keycap; wraps at spaces like toolkit_draw_text and returns the height. */
float toolkit_draw_text_with_keys(toolkit_canvas_t *canvas, const toolkit_text_t *text);
float toolkit_text_with_keys_height(toolkit_canvas_t *canvas, const toolkit_text_t *text);
/* Width of the text with keys on one line. */
float toolkit_text_with_keys_width(toolkit_canvas_t *canvas, const toolkit_text_t *text);

typedef struct {
    const char         *name;           /* "ic_fluent_search_20_regular" */
    toolkit_rectangle_t area;           /* square */
    toolkit_color_t     color;          /* glyph icons; colour icons keep their own colours */
} toolkit_icon_t;

void toolkit_draw_icon(toolkit_canvas_t *canvas, const toolkit_icon_t *icon);

typedef struct toolkit_image toolkit_image_t;

/* A premultiplied ARGB image from /usr/share/ocarina (tools/make_logo_image.py); NULL if missing. */
toolkit_image_t *toolkit_image_open(const char *path);
void toolkit_draw_image(toolkit_canvas_t *canvas, const toolkit_image_t *image, const toolkit_rectangle_t *area);

/* The OcarinaOs wallpaper "Aurora Tide" of docs/design/mockups.css. */
void toolkit_draw_wallpaper(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area);

/* ── Interaction (immediate mode, see docs/desktop/compositor.md#toolkit) ────────── */

enum {
    TOOLKIT_REGION_FOCUSABLE  = 1u << 0,   /* Tab reaches it; Enter and Space activate it */
    TOOLKIT_REGION_TEXT_INPUT = 1u << 1,   /* typed text goes to it while focused */
    TOOLKIT_REGION_CHECKED    = 1u << 2,   /* the chosen member of its group: Tab stops only here */
    TOOLKIT_REGION_DISABLED   = 1u << 3,   /* shown but inert: never hovered, pressed, focused or activated */
};

#define TOOLKIT_GROUP_LIMIT 32             /* radio groups are numbered 1 to 31 within one frame */

enum {
    TOOLKIT_HOVERED   = 1u << 0,
    TOOLKIT_PRESSED   = 1u << 1,
    TOOLKIT_FOCUSED   = 1u << 2,           /* set only after the keyboard was used, like Windows */
    TOOLKIT_ACTIVATED = 1u << 3,           /* clicked, or Enter/Space while focused, in this frame */
};

typedef struct {
    toolkit_rectangle_t area;
    uint32_t            flags;
    float              *scroll_offset;     /* NULL, or the offset the wheel moves while the pointer is inside */
    int                 group;             /* 0, or a radio group: the arrow keys move focus and choice between its members */
} toolkit_region_t;

/* Records a hit region for this frame (cut to the clip area) and returns its TOOLKIT_HOVERED... state. */
uint32_t toolkit_region(toolkit_canvas_t *canvas, const toolkit_region_t *region);
/* Forgets the keyboard focus, the pressed widget and an open dropdown; call before the first region of a new page. */
void toolkit_focus_reset(toolkit_canvas_t *canvas);

typedef enum {
    TOOLKIT_BUTTON_STANDARD,
    TOOLKIT_BUTTON_ACCENT,
} toolkit_button_style_t;

typedef struct {
    toolkit_rectangle_t    area;
    const char            *label;          /* NULL: icon only */
    const char            *icon;           /* NULL: label only; drawn after the label */
    toolkit_button_style_t style;
    float                  text_size;      /* 0: 14 */
    float                  radius;         /* 0: 4 */
    int                    disabled;
} toolkit_button_t;

/* Draws the keyboard focus ring around an area, for widgets an application draws itself. */
void toolkit_draw_focus_ring(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area, float radius);

/* Returns 1 when the button was activated in this frame. */
int toolkit_button(toolkit_canvas_t *canvas, const toolkit_button_t *button);

typedef struct {
    toolkit_rectangle_t area;
    char               *text;              /* UTF-8, edited in place */
    int                 capacity;          /* bytes, including the terminating zero */
    const char         *placeholder;
    const char         *icon;              /* NULL, or a leading icon such as the search glass */
    float               text_size;         /* 0: 14 */
} toolkit_text_field_t;

/* Returns 1 when the text changed in this frame. */
int toolkit_text_field(toolkit_canvas_t *canvas, const toolkit_text_field_t *field);

/* ── Choice controls (choice.c, dropdown.c; docs/desktop/compositor.md#controls) ─── */

typedef struct {
    toolkit_rectangle_t area;              /* the switch at the right end, "On"/"Off" left of it (78 px together); the whole area takes clicks */
    int                *on;
    int                 disabled;
} toolkit_toggle_t;

/* Returns 1 when the switch was flipped in this frame (click, Enter or Space). */
int toolkit_toggle(toolkit_canvas_t *canvas, const toolkit_toggle_t *toggle);

typedef struct {
    toolkit_rectangle_t area;              /* square: 20 in rows, 24 on large cards */
    int                 checked;
    int                 disabled;          /* a disabled ticked checkbox is the "always on" look */
} toolkit_mark_t;

/* The radio circle and the checkbox square alone, for cards and rows that take the click themselves. */
void toolkit_draw_radio(toolkit_canvas_t *canvas, const toolkit_mark_t *mark);
void toolkit_draw_checkbox(toolkit_canvas_t *canvas, const toolkit_mark_t *mark);

typedef struct {
    toolkit_rectangle_t area;              /* the box and its label; the whole area takes clicks */
    const char         *label;
    int                *checked;
    int                 disabled;
    float               text_size;         /* 0: 14 */
} toolkit_checkbox_t;

/* Returns 1 when the box was ticked or cleared in this frame. */
int toolkit_checkbox(toolkit_canvas_t *canvas, const toolkit_checkbox_t *checkbox);

typedef enum {
    TOOLKIT_CARD_CHOICE,                   /* one of several (radio): accent gradient and a 2 px accent border when chosen */
    TOOLKIT_CARD_TICK,                     /* on or off (checkbox): a soft accent fill and border when ticked */
    TOOLKIT_CARD_ROW,                      /* a list row: accent tint and a marker on the left when chosen */
} toolkit_card_style_t;

enum {
    TOOLKIT_CARD_QUIET    = 1u << 0,       /* no fill, dashed border: an advanced or secondary choice */
    TOOLKIT_CARD_DISABLED = 1u << 1,       /* dimmed, dashed and inert */
};

typedef struct {
    toolkit_rectangle_t  area;
    toolkit_card_style_t style;
    int                  chosen;
    int                  group;            /* TOOLKIT_CARD_CHOICE: a radio group number, 0: none */
    float                radius;           /* 0: 8 */
    uint32_t             flags;
} toolkit_card_t;

/* Draws the card's background, border and focus ring and returns its state; the caller draws the content on top. */
uint32_t toolkit_card(toolkit_canvas_t *canvas, const toolkit_card_t *card);

typedef struct {
    const char *label;
    const char *icon;                      /* NULL, or drawn before the label */
} toolkit_segment_t;

typedef struct {
    toolkit_rectangle_t      area;         /* split evenly between the segments */
    const toolkit_segment_t *segments;
    int                      count;
    int                     *selected;
    int                      group;        /* radio group number (1 to 31) for the arrow keys */
} toolkit_segmented_t;

/* Returns 1 when another segment was chosen in this frame. */
int toolkit_segmented(toolkit_canvas_t *canvas, const toolkit_segmented_t *segmented);

typedef struct {
    const char *label;
    const char *detail;                    /* NULL, or a second, smaller line in the open list */
} toolkit_option_t;

typedef struct {
    toolkit_rectangle_t     area;
    const toolkit_option_t *options;       /* must outlive the frame: the open list is drawn after the page */
    int                     count;
    int                    *selected;      /* the same: the list writes the choice at the end of the frame */
} toolkit_dropdown_t;

/* A closed dropdown shows the choice; activating it opens the list over the page. Returns 1 when the choice changed. */
int toolkit_dropdown(toolkit_canvas_t *canvas, const toolkit_dropdown_t *dropdown);

/* A rounded bar filled to fraction (0 to 1) with the accent gradient of docs/design/mockups.css. */
void toolkit_draw_progress(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area, float fraction);
