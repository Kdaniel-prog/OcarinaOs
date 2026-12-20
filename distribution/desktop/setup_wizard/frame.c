/* distribution/desktop/setup_wizard/frame.c — the wizard window: wallpaper, step sidebar and footer bar (docs/design/setup-mockup.html). */
#include "setup_wizard.h"
#include <math.h>
#include <stdio.h>

#define WINDOW_MARGIN_X        20.0f
#define READ_ALOUD_TEXT_CAPACITY 512
#define WINDOW_MARGIN_Y        16.0f
#define WINDOW_RADIUS          12.0f
#define WINDOW_FILL            0xDB202020u   /* --surface-mica */
#define SIDEBAR_WIDTH          296.0f
#define SIDEBAR_FILL           0x33000000u
#define SIDEBAR_PADDING_TOP    24.0f
#define SIDEBAR_PADDING_X      16.0f
#define SIDEBAR_PADDING_BOTTOM 20.0f
#define BRAND_INSET            8.0f
#define BRAND_LOGO_SIZE        40.0f
#define BRAND_GAP              12.0f
#define BRAND_BOTTOM           22.0f
#define BRAND_TITLE_SIZE       17.0f
#define SMALL_TEXT_SIZE        12.8f
#define STEP_HEIGHT            38.0f
#define STEP_GAP               2.0f
#define STEP_RADIUS            6.0f
#define STEP_PADDING           10.0f
#define STEP_CIRCLE            24.0f
#define STEP_CIRCLE_STROKE     1.5f
#define STEP_CIRCLE_COLOR      0x38FFFFFFu
#define STEP_RING              4.0f
#define STEP_CHECK_SIZE        14.0f
#define STEP_NUMBER_SIZE       12.0f
#define STEP_LABEL_SIZE        14.0f
#define MARKER_WIDTH           3.0f
#define MARKER_HEIGHT          16.0f
#define MARKER_RADIUS          1.5f
#define HINT_PADDING_TOP       14.0f
#define HINT_INSET             10.0f
#define HINT_ROW_HEIGHT        22.0f
#define HINT_ROW_GAP           8.0f
#define HINT_ICON_SIZE         18.0f
#define HINT_ICON_GAP          10.0f
#define MAIN_PADDING_TOP       28.0f
#define MAIN_PADDING_X         48.0f
#define BODY_PADDING_BOTTOM    20.0f
#define FOOTER_HEIGHT          76.0f
#define FOOTER_ICON_SIZE       20.0f
#define FOOTER_ICON_GAP        10.0f
#define FOOTER_TEXT_SIZE       14.0f
#define BUTTON_WIDTH           128.0f
#define BUTTON_HEIGHT          44.0f
#define BUTTON_TEXT_SIZE       15.0f
#define BUTTON_RADIUS          6.0f
#define BUTTON_GAP             10.0f
#define EYEBROW_SIZE           12.8f
#define EYEBROW_BOTTOM         4.0f
#define TITLE_SIZE             30.0f
#define LEAD_SIZE              15.0f
#define LEAD_TOP               6.0f
#define HEADING_BOTTOM         20.0f
#define HEADING_GAP            24.0f
#define READ_ALOUD_SIZE        48.0f
#define READ_ALOUD_ICON_SIZE   24.0f
#define READ_ALOUD_GAP         12.0f
#define READ_ALOUD_HOVER       0x3D4CC2FFu
#define READ_ALOUD_PRESSED     0x184CC2FFu
#define READ_ALOUD_STROKE      0x8C4CC2FFu   /* rgba(76, 194, 255, 0.55) */
#define SHORTCUT_TEXT_SIZE     16.5f         /* 28 px keycaps */
#define NUMBER_TEXT_LIMIT      4
#define EYEBROW_TEXT_LIMIT     32

static void line_draw(toolkit_canvas_t *canvas, const toolkit_rectangle_t *line) {
    toolkit_draw_box(canvas, &(toolkit_box_t){ *line, 0, TOOLKIT_COLOR_STROKE_SUBTLE, NULL, 0, 0 });
}

/* Only the sidebar's left corners are round: a rounded box clipped to the corner column, then a plain box. */
static void sidebar_background(toolkit_canvas_t *canvas, const toolkit_rectangle_t *window) {
    toolkit_rectangle_t sidebar = { window->x, window->y, SIDEBAR_WIDTH, window->height };
    toolkit_canvas_clip(canvas, &(toolkit_rectangle_t){ sidebar.x, sidebar.y, WINDOW_RADIUS, sidebar.height });
    toolkit_draw_box(canvas, &(toolkit_box_t){ sidebar, WINDOW_RADIUS, SIDEBAR_FILL, NULL, 0, 0 });
    toolkit_canvas_clip(canvas, NULL);
    toolkit_draw_box(canvas, &(toolkit_box_t){ { sidebar.x + WINDOW_RADIUS, sidebar.y, SIDEBAR_WIDTH - WINDOW_RADIUS - 1, sidebar.height }, 0, SIDEBAR_FILL, NULL, 0, 0 });
    line_draw(canvas, &(toolkit_rectangle_t){ sidebar.x + SIDEBAR_WIDTH - 1, sidebar.y, 1, sidebar.height });
}

static void brand_draw(toolkit_canvas_t *canvas, const setup_wizard_t *wizard, float x, float y) {
    toolkit_draw_image(canvas, wizard->logo, &(toolkit_rectangle_t){ x, y, BRAND_LOGO_SIZE, BRAND_LOGO_SIZE });
    float title_height = toolkit_text_line_height(canvas, BRAND_TITLE_SIZE), small_height = toolkit_text_line_height(canvas, SMALL_TEXT_SIZE);
    float text_x = x + BRAND_LOGO_SIZE + BRAND_GAP, top = y + (BRAND_LOGO_SIZE - title_height - small_height) / 2;
    toolkit_draw_text(canvas, &(toolkit_text_t){ "OcarinaOs Setup", text_x, top, BRAND_TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
    toolkit_draw_text(canvas, &(toolkit_text_t){ "Version 1.0", text_x, top + title_height, SMALL_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 });
}

typedef enum {
    STEP_LATER,
    STEP_DONE,
    STEP_ACTIVE,
} step_status_t;

static void step_circle(toolkit_canvas_t *canvas, const toolkit_rectangle_t *circle, int index, step_status_t status) {
    float radius = STEP_CIRCLE / 2;
    int active = status == STEP_ACTIVE;
    if (status == STEP_DONE) {
        toolkit_draw_box(canvas, &(toolkit_box_t){ *circle, radius, TOOLKIT_COLOR_ACCENT, NULL, 0, 0 });
        float inset = (STEP_CIRCLE - STEP_CHECK_SIZE) / 2;
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_checkmark_16_filled",
                                                     { circle->x + inset, circle->y + inset, STEP_CHECK_SIZE, STEP_CHECK_SIZE }, TOOLKIT_COLOR_TEXT_ON_ACCENT });
        return;
    }
    if (active)
        toolkit_draw_box(canvas, &(toolkit_box_t){ { circle->x - STEP_RING, circle->y - STEP_RING, STEP_CIRCLE + 2 * STEP_RING, STEP_CIRCLE + 2 * STEP_RING },
                                                   radius + STEP_RING, TOOLKIT_COLOR_ACCENT_TINT, NULL, 0, 0 });
    toolkit_color_t color = active ? TOOLKIT_COLOR_ACCENT : STEP_CIRCLE_COLOR;
    toolkit_draw_box(canvas, &(toolkit_box_t){ *circle, radius, 0, NULL, color, STEP_CIRCLE_STROKE });
    char number[NUMBER_TEXT_LIMIT];
    snprintf(number, sizeof(number), "%d", index + 1);
    toolkit_text_t text = { number, 0, 0, STEP_NUMBER_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, active ? TOOLKIT_COLOR_ACCENT : TOOLKIT_COLOR_TEXT_TERTIARY, 0 };
    text.x = circle->x + (STEP_CIRCLE - toolkit_text_width(canvas, &text)) / 2;
    text.y = circle->y + (STEP_CIRCLE - toolkit_text_line_height(canvas, STEP_NUMBER_SIZE)) / 2;
    toolkit_draw_text(canvas, &text);
}

/* A visited step (before the current one, with a page) is ticked and takes you back to its page, unless the page has no way back. */
static void step_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, int index, const toolkit_rectangle_t *row) {
    int done = index < (int)wizard->step && setup_page((setup_step_t)index), active = index == (int)wizard->step;
    int clickable = done && setup_page(wizard->step)->footer != SETUP_FOOTER_READ_ALOUD;
    uint32_t state = clickable ? toolkit_region(canvas, &(toolkit_region_t){ *row, TOOLKIT_REGION_FOCUSABLE, NULL, 0 }) : 0;
    if (state & TOOLKIT_ACTIVATED) wizard->requested_step = (setup_step_t)index;
    if (active || (state & TOOLKIT_HOVERED))
        toolkit_draw_box(canvas, &(toolkit_box_t){ *row, STEP_RADIUS, TOOLKIT_COLOR_CARD_HOVER, NULL, 0, 0 });
    if (active)
        toolkit_draw_box(canvas, &(toolkit_box_t){ { row->x, row->y + (row->height - MARKER_HEIGHT) / 2, MARKER_WIDTH, MARKER_HEIGHT },
                                                   MARKER_RADIUS, TOOLKIT_COLOR_ACCENT, NULL, 0, 0 });
    toolkit_rectangle_t circle = { row->x + STEP_PADDING, row->y + (row->height - STEP_CIRCLE) / 2, STEP_CIRCLE, STEP_CIRCLE };
    step_circle(canvas, &circle, index, done ? STEP_DONE : active ? STEP_ACTIVE : STEP_LATER);
    toolkit_color_t color = active ? TOOLKIT_COLOR_TEXT_PRIMARY : done ? TOOLKIT_COLOR_TEXT_SECONDARY : TOOLKIT_COLOR_TEXT_TERTIARY;
    toolkit_draw_text(canvas, &(toolkit_text_t){ setup_step_name((setup_step_t)index), circle.x + STEP_CIRCLE + BRAND_GAP,
                                                 row->y + (row->height - toolkit_text_line_height(canvas, STEP_LABEL_SIZE)) / 2, STEP_LABEL_SIZE,
                                                 active ? TOOLKIT_WEIGHT_SEMIBOLD : TOOLKIT_WEIGHT_REGULAR, color, 0 });
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, row, STEP_RADIUS);
}

typedef struct {
    const char *icon, *text;
} hint_t;

static const hint_t sidebar_hints[] = {
    { "ic_fluent_read_aloud_24_regular", "[Ctrl+Alt+R] reads any page aloud" },
    { "ic_fluent_keyboard_24_regular", "Move with [Tab] and [Enter]" },
};

#define SIDEBAR_HINT_COUNT ((int)(sizeof(sidebar_hints) / sizeof(sidebar_hints[0])))

static toolkit_text_t hint_text(const hint_t *hint, float x, float y, float width) {
    return (toolkit_text_t){ hint->text, x + HINT_ICON_SIZE + HINT_ICON_GAP, y, SMALL_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY,
                             width - HINT_ICON_SIZE - HINT_ICON_GAP };
}

/* The hint's text wraps at the width, so a row is as tall as its lines. */
static float hint_height(toolkit_canvas_t *canvas, const hint_t *hint, float width) {
    toolkit_text_t text = hint_text(hint, 0, 0, width);
    float height = toolkit_text_with_keys_height(canvas, &text);
    return height > HINT_ROW_HEIGHT ? height : HINT_ROW_HEIGHT;
}

static float hint_row(toolkit_canvas_t *canvas, const hint_t *hint, const toolkit_rectangle_t *row) {
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ hint->icon, { row->x, row->y + (HINT_ROW_HEIGHT - HINT_ICON_SIZE) / 2, HINT_ICON_SIZE, HINT_ICON_SIZE },
                                                 TOOLKIT_COLOR_TEXT_SECONDARY });
    toolkit_text_t text = hint_text(hint, row->x, row->y, row->width);
    float height = toolkit_draw_text_with_keys(canvas, &text);
    return height > HINT_ROW_HEIGHT ? height : HINT_ROW_HEIGHT;
}

static toolkit_rectangle_t window_area(const toolkit_canvas_t *canvas) {
    return (toolkit_rectangle_t){ WINDOW_MARGIN_X, WINDOW_MARGIN_Y, toolkit_canvas_width(canvas) - 2 * WINDOW_MARGIN_X,
                                  toolkit_canvas_height(canvas) - 2 * WINDOW_MARGIN_Y };
}

/* The line above the hints at the bottom of the sidebar. */
static float hints_top(toolkit_canvas_t *canvas, const toolkit_rectangle_t *window) {
    float rows_width = SIDEBAR_WIDTH - 2 * SIDEBAR_PADDING_X - 2 * HINT_INSET, rows_height = (SIDEBAR_HINT_COUNT - 1) * HINT_ROW_GAP;
    for (int index = 0; index < SIDEBAR_HINT_COUNT; index++) rows_height += hint_height(canvas, &sidebar_hints[index], rows_width);
    return window->y + window->height - SIDEBAR_PADDING_BOTTOM - HINT_PADDING_TOP - rows_height;
}

/* The rows get shorter on a low screen (a 768-line laptop), so the last step stays above the hints. */
static void steps_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard) {
    toolkit_rectangle_t window = window_area(canvas);
    float left = window.x + SIDEBAR_PADDING_X, width = SIDEBAR_WIDTH - 2 * SIDEBAR_PADDING_X;
    float y = window.y + SIDEBAR_PADDING_TOP + BRAND_LOGO_SIZE + BRAND_BOTTOM;
    float pitch = fminf(STEP_HEIGHT + STEP_GAP, (hints_top(canvas, &window) - STEP_GAP - y) / SETUP_STEP_COUNT);
    for (int index = 0; index < SETUP_STEP_COUNT; index++, y += pitch)
        step_draw(canvas, wizard, index, &(toolkit_rectangle_t){ left, y, width, pitch - STEP_GAP });
}

static void sidebar_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const toolkit_rectangle_t *window) {
    sidebar_background(canvas, window);
    float left = window->x + SIDEBAR_PADDING_X, width = SIDEBAR_WIDTH - 2 * SIDEBAR_PADDING_X;
    brand_draw(canvas, wizard, left + BRAND_INSET, window->y + SIDEBAR_PADDING_TOP);
    float rows_width = width - 2 * HINT_INSET, top = hints_top(canvas, window);
    line_draw(canvas, &(toolkit_rectangle_t){ left, top, width, 1 });
    float y = top + HINT_PADDING_TOP;
    for (int index = 0; index < SIDEBAR_HINT_COUNT; index++)
        y += hint_row(canvas, &sidebar_hints[index], &(toolkit_rectangle_t){ left + HINT_INSET, y, rows_width, 0 }) + HINT_ROW_GAP;
}

static void read_aloud_button(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const toolkit_rectangle_t *area) {
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ *area, TOOLKIT_REGION_FOCUSABLE, NULL, 0 });
    if (state & TOOLKIT_ACTIVATED) setup_read_aloud(wizard);
    toolkit_color_t fill = (state & TOOLKIT_PRESSED) ? READ_ALOUD_PRESSED : (state & TOOLKIT_HOVERED) ? READ_ALOUD_HOVER : TOOLKIT_COLOR_ACCENT_TINT;
    toolkit_draw_box(canvas, &(toolkit_box_t){ *area, READ_ALOUD_SIZE / 2, fill, NULL, READ_ALOUD_STROKE, 1 });
    float inset = (READ_ALOUD_SIZE - READ_ALOUD_ICON_SIZE) / 2;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_read_aloud_24_regular", { area->x + inset, area->y + inset, READ_ALOUD_ICON_SIZE, READ_ALOUD_ICON_SIZE },
                                                 TOOLKIT_COLOR_TEXT_PRIMARY });
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, area, READ_ALOUD_SIZE / 2);
}

/* The width of the keycaps "Ctrl + Alt + R", the gap and the round button. */
static float read_aloud_control_width(toolkit_canvas_t *canvas) {
    toolkit_text_t keys = { "[Ctrl] + [Alt] + [R]", 0, 0, SHORTCUT_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_TERTIARY, 0 };
    return toolkit_text_with_keys_width(canvas, &keys) + READ_ALOUD_GAP + READ_ALOUD_SIZE;
}

/* The keycaps "Ctrl + Alt + R" and the round read-aloud button at the right end; returns their width. */
static float read_aloud_control(toolkit_canvas_t *canvas, setup_wizard_t *wizard, float right, float top) {
    toolkit_rectangle_t button = { right - READ_ALOUD_SIZE, top, READ_ALOUD_SIZE, READ_ALOUD_SIZE };
    read_aloud_button(canvas, wizard, &button);
    toolkit_text_t keys = { "[Ctrl] + [Alt] + [R]", 0, 0, SHORTCUT_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_TERTIARY, 0 };
    float width = toolkit_text_with_keys_width(canvas, &keys);
    keys.x = button.x - READ_ALOUD_GAP - width;
    keys.y = top + (READ_ALOUD_SIZE - toolkit_text_with_keys_height(canvas, &keys)) / 2;
    toolkit_draw_text_with_keys(canvas, &keys);
    return width + READ_ALOUD_GAP + READ_ALOUD_SIZE;
}

/* "Step N of 14", the title and the lead at the top of the page; returns the height they took. */
static float heading_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const toolkit_rectangle_t *main) {
    const char *title, *lead;
    setup_page_heading(wizard, &title, &lead);
    float control = read_aloud_control(canvas, wizard, main->x + main->width, main->y);
    float width = main->width - control - HEADING_GAP, y = main->y;
    char eyebrow[EYEBROW_TEXT_LIMIT];
    snprintf(eyebrow, sizeof(eyebrow), "Step %d of %d", (int)wizard->step + 1, SETUP_STEP_COUNT);
    y += toolkit_draw_text(canvas, &(toolkit_text_t){ eyebrow, main->x, y, EYEBROW_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_ACCENT, 0 }) + EYEBROW_BOTTOM;
    y += toolkit_draw_text(canvas, &(toolkit_text_t){ title, main->x, y, TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, width }) + LEAD_TOP;
    y += toolkit_draw_text(canvas, &(toolkit_text_t){ lead, main->x, y, LEAD_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, width });
    return y + HEADING_BOTTOM - main->y;
}

setup_layout_t setup_frame_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard) {
    toolkit_draw_wallpaper(canvas, &(toolkit_rectangle_t){ 0, 0, toolkit_canvas_width(canvas), toolkit_canvas_height(canvas) });
    toolkit_rectangle_t window = window_area(canvas);
    toolkit_draw_box(canvas, &(toolkit_box_t){ window, WINDOW_RADIUS, WINDOW_FILL, NULL, 0, 0 });
    sidebar_draw(canvas, wizard, &window);
    toolkit_draw_box(canvas, &(toolkit_box_t){ window, WINDOW_RADIUS, 0, NULL, TOOLKIT_COLOR_STROKE_SUBTLE, 1 });
    float main_x = window.x + SIDEBAR_WIDTH, main_width = window.width - SIDEBAR_WIDTH;
    toolkit_rectangle_t main = { main_x + MAIN_PADDING_X, window.y + MAIN_PADDING_TOP, main_width - 2 * MAIN_PADDING_X,
                                 window.height - MAIN_PADDING_TOP - FOOTER_HEIGHT - BODY_PADDING_BOTTOM };
    const setup_page_t *page = setup_page(wizard->step);
    float heading = page->title ? heading_draw(canvas, wizard, &main) : 0;
    setup_layout_t layout = {
        { main.x, main.y + heading, main.width, main.height - heading },
        { main_x, window.y + window.height - FOOTER_HEIGHT, main_width, FOOTER_HEIGHT },
        page->footer == SETUP_FOOTER_READ_ALOUD ? read_aloud_control_width(canvas) : 2 * BUTTON_WIDTH + BUTTON_GAP,
    };
    line_draw(canvas, &(toolkit_rectangle_t){ layout.footer.x, layout.footer.y, layout.footer.width - 1, 1 });
    return layout;
}

void setup_footer_note(toolkit_canvas_t *canvas, const setup_layout_t *layout, const char *icon, const char *text) {
    const toolkit_rectangle_t *footer = &layout->footer;
    float left = footer->x + MAIN_PADDING_X, middle = footer->y + footer->height / 2;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ icon, { left, middle - FOOTER_ICON_SIZE / 2, FOOTER_ICON_SIZE, FOOTER_ICON_SIZE }, TOOLKIT_COLOR_TEXT_SECONDARY });
    float note_x = left + FOOTER_ICON_SIZE + FOOTER_ICON_GAP;
    float controls = layout->controls_width + MAIN_PADDING_X + FOOTER_ICON_GAP;
    toolkit_text_t note = { text, note_x, 0, FOOTER_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY,
                            footer->x + footer->width - controls - note_x };
    note.y = middle - toolkit_text_height(canvas, &note) / 2;
    toolkit_draw_text(canvas, &note);
}

typedef enum {
    FOOTER_BACK,
    FOOTER_NEXT,
    FOOTER_INSTALL,
} footer_button_t;

static int footer_button(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area, footer_button_t kind, int disabled) {
    static const char *const labels[] = { [FOOTER_BACK] = "Back", [FOOTER_NEXT] = "Next", [FOOTER_INSTALL] = "Install" };
    static const char *const icons[] = { [FOOTER_BACK] = NULL, [FOOTER_NEXT] = "ic_fluent_arrow_right_24_regular", [FOOTER_INSTALL] = "ic_fluent_arrow_download_20_regular" };
    toolkit_button_t button = { *area, labels[kind], icons[kind], kind == FOOTER_BACK ? TOOLKIT_BUTTON_STANDARD : TOOLKIT_BUTTON_ACCENT,
                                BUTTON_TEXT_SIZE, BUTTON_RADIUS, disabled, kind == FOOTER_INSTALL };
    return toolkit_button(canvas, &button);
}

/* Back and Next (or Install) at the right of the footer. */
static void buttons_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const toolkit_rectangle_t *footer) {
    float right = footer->x + footer->width - MAIN_PADDING_X, top = footer->y + (footer->height - BUTTON_HEIGHT) / 2;
    setup_step_t back = setup_neighbour_step(wizard, -1), next = setup_neighbour_step(wizard, 1);
    toolkit_rectangle_t next_area = { right - BUTTON_WIDTH, top, BUTTON_WIDTH, BUTTON_HEIGHT }, back_area = next_area;
    const setup_page_t *page = setup_page(wizard->step);
    footer_button_t forward = page->footer == SETUP_FOOTER_INSTALL ? FOOTER_INSTALL : FOOTER_NEXT;
    if (next != SETUP_STEP_COUNT) back_area.x -= BUTTON_WIDTH + BUTTON_GAP;
    if (back != SETUP_STEP_COUNT && footer_button(canvas, &back_area, FOOTER_BACK, 0) && !(page->back && page->back(wizard))) wizard->requested_step = back;
    if (next != SETUP_STEP_COUNT && footer_button(canvas, &next_area, forward, !setup_can_continue(wizard))) wizard->requested_step = next;
}

/* The footer's buttons or read-aloud control, then the step list: drawn after the page, so Tab reaches the page first. */
void setup_frame_controls_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout) {
    const toolkit_rectangle_t *footer = &layout->footer;
    if (setup_page(wizard->step)->footer == SETUP_FOOTER_READ_ALOUD)
        read_aloud_control(canvas, wizard, footer->x + footer->width - MAIN_PADDING_X, footer->y + (footer->height - READ_ALOUD_SIZE) / 2);
    else buttons_draw(canvas, wizard, footer);
    steps_draw(canvas, wizard);
}

void setup_read_aloud(const setup_wizard_t *wizard) {
    const char *title, *lead;
    char text[READ_ALOUD_TEXT_CAPACITY];
    setup_page_heading(wizard, &title, &lead);
    if (title) snprintf(text, sizeof(text), "Step %d of %d. %s %s", (int)wizard->step + 1, SETUP_STEP_COUNT, title, lead ? lead : "");
    else snprintf(text, sizeof(text), "%s", setup_step_name(wizard->step));
    toolkit_speak(wizard->window, &(toolkit_speech_t){ text, NULL, NULL });
    printf("[setup] read aloud: %s\n", text);
    fflush(stdout);
}
