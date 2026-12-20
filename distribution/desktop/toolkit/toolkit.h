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
struct wl_display;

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

/* A layer surface of the desktop shell (zwlr_layer_shell_v1, docs/desktop/shell.md) instead of a window. */
typedef enum {
    TOOLKIT_LAYER_BACKGROUND,               /* the wallpaper and the desktop icons */
    TOOLKIT_LAYER_BOTTOM,
    TOOLKIT_LAYER_TOP,                      /* the taskbar, over the windows */
    TOOLKIT_LAYER_OVERLAY,
} toolkit_layer_kind_t;

enum {
    TOOLKIT_ANCHOR_TOP    = 1u << 0,
    TOOLKIT_ANCHOR_BOTTOM = 1u << 1,
    TOOLKIT_ANCHOR_LEFT   = 1u << 2,
    TOOLKIT_ANCHOR_RIGHT  = 1u << 3,
};

typedef enum {
    TOOLKIT_KEYBOARD_NONE,
    TOOLKIT_KEYBOARD_EXCLUSIVE,             /* takes every key while shown (an open Start menu) */
    TOOLKIT_KEYBOARD_ON_DEMAND,             /* gets the keyboard when clicked, like a window */
} toolkit_keyboard_t;

typedef struct {
    toolkit_layer_kind_t kind;
    uint32_t             anchor;            /* TOOLKIT_ANCHOR_* */
    float                width, height;     /* logical pixels; 0 stretches between the anchors on both sides */
    float                exclusive_zone;    /* logical pixels windows keep clear of; 0: none; -1: covers the whole screen */
    toolkit_keyboard_t   keyboard;
    const char          *name_space;        /* "taskbar": the compositor sends the Windows key to it */
} toolkit_layer_t;

typedef struct {
    const char               *title;
    float                     scale;        /* 1.0 Standard, 1.25 Large (default), 1.5 Extra large */
    int                       fullscreen;
    toolkit_window_handlers_t handlers;
    const char               *app_id;       /* the program's desktop entry name ("ocarina-files"): the taskbar's icon */
    const toolkit_layer_t    *layer;        /* NULL: an ordinary window */
} toolkit_window_options_t;

toolkit_window_t *toolkit_window_create(const toolkit_window_options_t *options);

/* A new size for a layer surface (the taskbar growing for its Start menu), in logical pixels. */
void toolkit_window_set_layer_size(toolkit_window_t *window, float width, float height);
void toolkit_window_set_keyboard(toolkit_window_t *window, toolkit_keyboard_t keyboard);
/* Inside the draw handler: the pointer reaches the window only in the areas added this frame; none added: everywhere. */
void toolkit_input_area(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area);

/* Dispatches Wayland events and draws when something changed, until the window closes; 0 on a normal close. */
int  toolkit_window_run(toolkit_window_t *window);
/* Text and icon size: every logical size is multiplied by the scale from the next frame on (1.0, 1.25, 1.5). */
void toolkit_window_set_scale(toolkit_window_t *window, float scale);
/* Strong colours and thick outlines over a black background (docs/desktop/compositor.md#high-contrast). */
void toolkit_window_set_high_contrast(toolkit_window_t *window, int on);
/* Text size, high contrast and read aloud from /etc/ocarina/accessibility.conf, applied again whenever Settings changes it. */
void toolkit_window_follow_accessibility(toolkit_window_t *window);

#define TOOLKIT_SOURCE_LIMIT 6             /* the taskbar uses 4: accessibility, tray, network and the Recycle Bin */

/* A descriptor the loop also waits on (a timerfd, a socket); ready runs when it is readable and returns 1 when the window must redraw. */
typedef struct {
    int    descriptor;
    int  (*ready)(int descriptor, void *context);
    void  *context;
} toolkit_source_t;

/* The screen's size in logical pixels at the window's scale (a Start menu sizes itself to it). */
void toolkit_screen_size(const toolkit_window_t *window, float *width, float *height);
/* The window's Wayland connection, for a program that binds more protocols on it (the taskbar's window list);
   their events are dispatched by toolkit_window_run. */
struct wl_display *toolkit_window_display(const toolkit_window_t *window);
/* Draws the window again soon: state changed outside a toolkit event. */
void toolkit_window_redraw(toolkit_window_t *window);

/* Returns 0, or -1 when TOOLKIT_SOURCE_LIMIT sources are already watched. */
int  toolkit_window_add_source(toolkit_window_t *window, const toolkit_source_t *source);
/* Stops waiting on the descriptor; the caller closes it. */
void toolkit_window_remove_source(toolkit_window_t *window, int descriptor);

/* ── Read aloud (speech.c, the voice service of docs/desktop/voice.md) ─────────── */

typedef struct {
    const char *language;               /* the language of the window's own text, as an eSpeak NG language name: "en" */
    const char *variant;                /* eSpeak NG voice variant: "f1" */
    float       speed;                  /* 1.0: 175 words per minute */
    int         read_focus;             /* Tab and the arrow keys read the focused control's name */
} toolkit_voice_t;

/* The voice every later request uses; the strings are copied. */
void toolkit_window_set_voice(toolkit_window_t *window, const toolkit_voice_t *voice);

typedef struct {
    const char *text;                   /* UTF-8 */
    const char *language;               /* NULL: the window's language; "hu" for a Hungarian sample */
    const char *variant;                /* NULL: the window's voice */
} toolkit_speech_t;

/* Speaks the text, cutting off whatever is still being read; does nothing when the voice service is not running. */
void toolkit_speak(toolkit_window_t *window, const toolkit_speech_t *speech);
/* Reads the text when the user asked for the focus to be read aloud: a list's own cursor moved (File Explorer's arrow keys). */
void toolkit_speak_focus_name(toolkit_window_t *window, const char *text);
/* Ends toolkit_window_run after the current event, as if the compositor had closed the window. */
void toolkit_window_close(toolkit_window_t *window);
void toolkit_window_set_title(toolkit_window_t *window, const char *title);
/* Window management requests for the title bar (chrome.c draws one). */
void toolkit_window_minimize(toolkit_window_t *window);
void toolkit_window_toggle_maximize(toolkit_window_t *window);
int  toolkit_window_maximized(const toolkit_window_t *window);
/* Whether the window has the keyboard (its title bar is drawn brighter). */
int  toolkit_window_active(const toolkit_window_t *window);
/* Inside the draw handler: draw again after this many milliseconds (a clock); the shortest delay asked for in a frame wins. */
void toolkit_redraw_after(toolkit_canvas_t *canvas, int milliseconds);
/* Where the pointer is, in logical pixels (-1 outside the window); for widgets that use the position (a slider, a map). */
void toolkit_pointer_position(const toolkit_canvas_t *canvas, float *x, float *y);

enum {
    TOOLKIT_MODIFIER_CONTROL = 1u << 0,
    TOOLKIT_MODIFIER_SHIFT   = 1u << 1,
    TOOLKIT_MODIFIER_ALT     = 1u << 2,
};

/* The TOOLKIT_MODIFIER_* keys held now, for Ctrl+click and Shift+click. */
uint32_t toolkit_modifiers(const toolkit_canvas_t *canvas);
/* Whether a text field has the keyboard focus: Ctrl+C and Delete then belong to the text, not to the program. */
int toolkit_window_typing(const toolkit_window_t *window);

/* ── Drawing (inside the draw handler) ──────────────────────────────────── */

float toolkit_canvas_width(const toolkit_canvas_t *canvas);
float toolkit_canvas_height(const toolkit_canvas_t *canvas);
/* Limits drawing to the area until the next call; NULL draws everywhere again. */
void  toolkit_canvas_clip(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area);

typedef struct {
    toolkit_rectangle_t area;
    int                 clipped;
} toolkit_clip_t;

/* Narrows the clip to the area inside the current one (a card inside a scrolled page); returns the clip to restore. */
toolkit_clip_t toolkit_clip_narrow(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area);
void toolkit_clip_restore(toolkit_canvas_t *canvas, const toolkit_clip_t *saved);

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

#define TOOLKIT_GRAPH_LIMIT 128

typedef struct {
    toolkit_rectangle_t area;
    const float        *values;            /* percents, oldest first; at most TOOLKIT_GRAPH_LIMIT */
    int                 count;
    int                 slots;             /* how many values the full width holds; the newest sits at the right edge */
    toolkit_color_t     color;             /* the line; the area under it is the same colour at 22% */
} toolkit_graph_t;

/* A load graph like Task Manager's: the values as a thin line over a faint filled area, inside the area's frame. */
void toolkit_draw_graph(toolkit_canvas_t *canvas, const toolkit_graph_t *graph);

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
/* One line cut with "…" to fit maximum_width (a file name in a list); returns the height it took. */
float toolkit_draw_text_fitted(toolkit_canvas_t *canvas, const toolkit_text_t *text);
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
/* A PNG or JPEG photo cut to its centre square and scaled to size x size pixels; NULL if it cannot be read. */
toolkit_image_t *toolkit_image_load(const char *path, int size);
/* Writes the image as a PNG file; 0 or -1. */
int  toolkit_image_save(const toolkit_image_t *image, const char *path);
void toolkit_image_close(toolkit_image_t *image);
void toolkit_draw_image(toolkit_canvas_t *canvas, const toolkit_image_t *image, const toolkit_rectangle_t *area);
/* Draws the image inside the circle that fills the square area (account pictures). */
void toolkit_draw_image_round(toolkit_canvas_t *canvas, const toolkit_image_t *image, const toolkit_rectangle_t *area);
/* A transparent image of the size in logical pixels at the window's scale, for toolkit_vector_draw; NULL if out of memory. */
toolkit_image_t *toolkit_image_create(const toolkit_canvas_t *canvas, float width, float height);

/* ── Vector drawings (vector.c): an SVG parsed once, its shapes repainted per drawing ── */

typedef struct toolkit_vector toolkit_vector_t;

typedef struct {
    toolkit_color_t fill, stroke;          /* 0: none */
    float           stroke_width;          /* in the drawing's units */
} toolkit_vector_paint_t;

typedef struct {
    toolkit_rectangle_t view;              /* the part of the drawing that fills the image, in the drawing's units */
    /* Called for each shape with its id (or its group's, "" for none) and its paint from the file; returns 0 to leave it out. */
    int  (*paint)(const char *id, toolkit_vector_paint_t *paint, void *context);
    void  *context;
} toolkit_vector_style_t;

toolkit_vector_t *toolkit_vector_open(const char *path);
/* Draws the painted shapes over the image (several calls make layers). */
void toolkit_vector_draw(toolkit_image_t *image, toolkit_vector_t *vector, const toolkit_vector_style_t *style);

/* The OcarinaOs wallpaper "Aurora Tide" of docs/design/mockups.css. */
void toolkit_draw_wallpaper(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area);

/* ── Interaction (immediate mode, see docs/desktop/compositor.md#toolkit) ────────── */

enum {
    TOOLKIT_REGION_FOCUSABLE  = 1u << 0,   /* Tab reaches it; Enter and Space activate it */
    TOOLKIT_REGION_TEXT_INPUT = 1u << 1,   /* typed text goes to it while focused */
    TOOLKIT_REGION_CHECKED    = 1u << 2,   /* chosen (read as "selected"); in a group Tab stops only here */
    TOOLKIT_REGION_DISABLED   = 1u << 3,   /* shown but inert: never hovered, pressed, focused or activated */
    TOOLKIT_REGION_ADJUSTABLE = 1u << 4,   /* Left and Right (Up and Down) step its value while focused */
    TOOLKIT_REGION_MENU_ITEM  = 1u << 5,   /* in a group: the arrow keys move the focus to it without choosing it */
};

#define TOOLKIT_GROUP_LIMIT 32             /* radio groups are numbered 1 to 31 within one frame */

enum {
    TOOLKIT_HOVERED   = 1u << 0,
    TOOLKIT_PRESSED   = 1u << 1,
    TOOLKIT_FOCUSED   = 1u << 2,           /* set only after the keyboard was used, like Windows */
    TOOLKIT_ACTIVATED = 1u << 3,           /* clicked, or Enter/Space while focused, in this frame */
    TOOLKIT_DRAGGED   = 1u << 4,           /* the pointer button went down on it and is still held, wherever the pointer is */
    TOOLKIT_SECONDARY = 1u << 5,           /* right-clicked, long-pressed, or the Menu key or Shift+F10 while focused, in this frame */
    TOOLKIT_DOUBLE    = 1u << 6,           /* with TOOLKIT_ACTIVATED: the second click of a double click */
};

typedef struct {
    toolkit_rectangle_t area;
    uint32_t            flags;
    float              *scroll_offset;     /* NULL, or the offset the wheel moves while the pointer is inside */
    int                 group;             /* 0, or a radio group: the arrow keys move focus and choice between its members */
} toolkit_region_t;

/* What a control is, read aloud after its name in Windows Narrator's words; widgets set their own. */
typedef enum {
    TOOLKIT_ROLE_NONE, TOOLKIT_ROLE_BUTTON, TOOLKIT_ROLE_CHECKBOX, TOOLKIT_ROLE_TOGGLE, TOOLKIT_ROLE_RADIO, TOOLKIT_ROLE_EDIT,
    TOOLKIT_ROLE_SLIDER, TOOLKIT_ROLE_COMBO_BOX, TOOLKIT_ROLE_LIST_ITEM, TOOLKIT_ROLE_TAB, TOOLKIT_ROLE_MENU_ITEM,
} toolkit_role_t;

/* Options for the next widget or region drawn; they apply to it alone (immediate mode, docs/desktop/compositor.md#read-aloud). */
typedef struct {
    const char    *name;                   /* read aloud when the keyboard focus reaches it, then the role and the state ("On") */
    int            first_focus;            /* takes the focus when nothing has it after toolkit_focus_reset; on a chosen item Enter stays the page's (docs/desktop/compositor.md#toolkit) */
    toolkit_role_t role;
} toolkit_next_t;

void toolkit_next(toolkit_canvas_t *canvas, const toolkit_next_t *next);

/* Records a hit region for this frame (cut to the clip area) and returns its TOOLKIT_HOVERED... state. */
uint32_t toolkit_region(toolkit_canvas_t *canvas, const toolkit_region_t *region);
/* Forgets the keyboard focus, the pressed widget, an open dropdown and the key repeat; call before the first region of a new page. */
void toolkit_focus_reset(toolkit_canvas_t *canvas);
/* The whole area (not cut to a clip) of the region the keyboard focus moved to in the last frame; 0 if none moved. */
int  toolkit_focus_moved_area(toolkit_canvas_t *canvas, toolkit_rectangle_t *area);
/* Steps of the arrow keys for the focused TOOLKIT_REGION_ADJUSTABLE region recorded last: -1, 0 or 1. */
int  toolkit_region_last_step(toolkit_canvas_t *canvas);

/* The character the key with this evdev code types without modifiers in the current keymap ("" if none); 1 for a letter. */
int  toolkit_key_label(const toolkit_canvas_t *canvas, uint32_t code, char *text, int capacity);
/* The evdev code of the key pressed last, 0 before the first key. */
uint32_t toolkit_last_key(const toolkit_canvas_t *canvas);
/* The next focusable region drawn in this frame takes the keyboard focus (a page's first field, a password field that just opened). */
void toolkit_focus_next(toolkit_canvas_t *canvas);
/* Makes every region recorded so far in this frame inert and covers the window, for a dialog drawn next. */
void toolkit_modal_begin(toolkit_canvas_t *canvas);

typedef enum {
    TOOLKIT_BUTTON_STANDARD,
    TOOLKIT_BUTTON_ACCENT,
    TOOLKIT_BUTTON_DANGER,                 /* a destructive action such as "Format C:" */
} toolkit_button_style_t;

typedef struct {
    toolkit_rectangle_t    area;
    const char            *label;          /* NULL: icon only */
    const char            *icon;           /* NULL: label only; drawn after the label */
    toolkit_button_style_t style;
    float                  text_size;      /* 0: 14 */
    float                  radius;         /* 0: 4 */
    int                    disabled;
    int                    icon_leading;   /* 1: the icon before the label ("Install", "Restart now") */
} toolkit_button_t;

/* Draws the keyboard focus ring around an area, for widgets an application draws itself. */
void toolkit_draw_focus_ring(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area, float radius);

/* Returns 1 when the button was activated in this frame. */
int toolkit_button(toolkit_canvas_t *canvas, const toolkit_button_t *button);

/* ── Context menu (menu.c) ──────────────────────────────────────────────── */

typedef struct {
    int   open;
    int   fresh;                           /* opened since the last frame: its first item takes the focus */
    float x, y;                            /* where it opened: the pointer, or the focused item */
} toolkit_menu_state_t;

typedef struct {
    const char *icon;                      /* NULL: none */
    const char *label;
    const char *shortcut;                  /* NULL, or the key that does the same ("Del") */
    int         separator_before;
    int         disabled;
} toolkit_menu_item_t;

typedef struct {
    toolkit_menu_state_t      *state;
    const toolkit_menu_item_t *items;
    int                        count;
} toolkit_menu_t;

void toolkit_menu_open(toolkit_menu_state_t *state, float x, float y);
/* Draws the open menu over everything drawn before it (draw it last); returns the item chosen in this frame, or -1.
   A click beside the menu closes it; the menu uses radio group TOOLKIT_GROUP_LIMIT - 1 for its arrow keys. */
int  toolkit_menu(toolkit_canvas_t *canvas, const toolkit_menu_t *menu);
/* Esc closes an open menu; returns 1 when it used the key. */
int  toolkit_menu_key(toolkit_menu_state_t *state, const toolkit_key_t *key);

typedef struct {
    const char *title;                     /* NULL: the window's title */
    const char *icon;                      /* NULL, or the program's icon before the title */
} toolkit_title_bar_t;

/* The title bar across the top (drag to move, double-click to maximize, minimize, maximize and close); returns its height.
   The window's edges resize it without any call. */
float toolkit_title_bar(toolkit_canvas_t *canvas, const toolkit_title_bar_t *bar);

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

typedef struct {
    toolkit_text_field_t field;            /* icon must be NULL: the eye button sits at the right end */
    int                 *hidden;           /* dots while set; the eye button flips it */
} toolkit_password_field_t;

/* A text field that shows dots instead of the text until the eye button is pressed; returns 1 when the text changed. */
int toolkit_password_field(toolkit_canvas_t *canvas, const toolkit_password_field_t *password);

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
    TOOLKIT_CARD_STATIC   = 1u << 2,       /* drawn as it is but takes no input: an "Always on" choice, an information card */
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

/* The colours of a chosen permission answer (docs/design/mockups.css .ask, .allow, .never). */
typedef enum {
    TOOLKIT_TONE_NEUTRAL,
    TOOLKIT_TONE_POSITIVE,
    TOOLKIT_TONE_NEGATIVE,
} toolkit_tone_t;

typedef struct {
    toolkit_segment_t segment;
    toolkit_tone_t    tone;
} toolkit_permission_option_t;

/* The Ask / Allow / Never picker (.permission-choice): 44 px segments as wide as their label; the chosen one takes its tone and an outline. */
typedef struct {
    float                              x, y;
    const toolkit_permission_option_t *options;
    int                                count;
    int                               *selected;
    int                                group;   /* radio group number (1 to 31) for the arrow keys */
} toolkit_permission_choice_t;

/* Returns 1 when another answer was chosen in this frame. */
int   toolkit_permission_choice(toolkit_canvas_t *canvas, const toolkit_permission_choice_t *choice);
float toolkit_permission_choice_height(void);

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

typedef struct {
    toolkit_rectangle_t area;              /* the track runs along the middle; the knob is 20 px */
    float              *value;             /* minimum to maximum, in steps */
    float               minimum, maximum, step;
} toolkit_slider_t;

/* Drag, click on the track, or Left and Right while focused; returns 1 when the value changed in this frame. */
int toolkit_slider(toolkit_canvas_t *canvas, const toolkit_slider_t *slider);

/* A rounded bar filled to fraction (0 to 1) with the accent gradient of docs/design/mockups.css. */
void toolkit_draw_progress(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area, float fraction);
