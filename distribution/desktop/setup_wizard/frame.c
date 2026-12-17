/* distribution/desktop/setup_wizard/frame.c — the wizard window: wallpaper, step sidebar and footer bar (docs/design/setup-mockup.html). */
#include "setup_wizard.h"
#include <stdio.h>

#define WINDOW_MARGIN_X        20.0f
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
#define NEXT_WIDTH             128.0f
#define NEXT_HEIGHT            44.0f
#define NEXT_TEXT_SIZE         15.0f
#define NEXT_RADIUS            6.0f
#define NUMBER_TEXT_LIMIT      4

static const char *const step_names[SETUP_STEP_COUNT] = {
    "Language", "Text size and voice", "Keyboard", "Time zone", "Date and time", "Network", "Personal or work",
    "Disk", "Account", "Privacy", "Apps", "Summary", "Install", "Done",
};

const char *setup_step_name(setup_step_t step) {
    return step_names[step];
}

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

static void step_circle(toolkit_canvas_t *canvas, const toolkit_rectangle_t *circle, int index, setup_step_t current) {
    float radius = STEP_CIRCLE / 2;
    if (index < (int)current) {
        toolkit_draw_box(canvas, &(toolkit_box_t){ *circle, radius, TOOLKIT_COLOR_ACCENT, NULL, 0, 0 });
        float inset = (STEP_CIRCLE - STEP_CHECK_SIZE) / 2;
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_checkmark_16_filled",
                                                     { circle->x + inset, circle->y + inset, STEP_CHECK_SIZE, STEP_CHECK_SIZE }, TOOLKIT_COLOR_TEXT_ON_ACCENT });
        return;
    }
    int active = index == (int)current;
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

static void step_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, int index, const toolkit_rectangle_t *row) {
    int done = index < (int)wizard->step, active = index == (int)wizard->step;
    uint32_t state = done ? toolkit_region(canvas, &(toolkit_region_t){ *row, TOOLKIT_REGION_FOCUSABLE, NULL }) : 0;
    if (state & TOOLKIT_ACTIVATED) wizard->step = (setup_step_t)index;
    if (active || (state & TOOLKIT_HOVERED))
        toolkit_draw_box(canvas, &(toolkit_box_t){ *row, STEP_RADIUS, TOOLKIT_COLOR_CARD_HOVER, NULL, 0, 0 });
    if (active)
        toolkit_draw_box(canvas, &(toolkit_box_t){ { row->x, row->y + (STEP_HEIGHT - MARKER_HEIGHT) / 2, MARKER_WIDTH, MARKER_HEIGHT },
                                                   MARKER_RADIUS, TOOLKIT_COLOR_ACCENT, NULL, 0, 0 });
    toolkit_rectangle_t circle = { row->x + STEP_PADDING, row->y + (STEP_HEIGHT - STEP_CIRCLE) / 2, STEP_CIRCLE, STEP_CIRCLE };
    step_circle(canvas, &circle, index, wizard->step);
    toolkit_color_t color = active ? TOOLKIT_COLOR_TEXT_PRIMARY : done ? TOOLKIT_COLOR_TEXT_SECONDARY : TOOLKIT_COLOR_TEXT_TERTIARY;
    toolkit_draw_text(canvas, &(toolkit_text_t){ step_names[index], circle.x + STEP_CIRCLE + BRAND_GAP,
                                                 row->y + (STEP_HEIGHT - toolkit_text_line_height(canvas, STEP_LABEL_SIZE)) / 2, STEP_LABEL_SIZE,
                                                 active ? TOOLKIT_WEIGHT_SEMIBOLD : TOOLKIT_WEIGHT_REGULAR, color, 0 });
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, row, STEP_RADIUS);
}

static void hint_row(toolkit_canvas_t *canvas, const char *icon, const char *text, const toolkit_rectangle_t *row) {
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ icon, { row->x, row->y + (HINT_ROW_HEIGHT - HINT_ICON_SIZE) / 2, HINT_ICON_SIZE, HINT_ICON_SIZE },
                                                 TOOLKIT_COLOR_TEXT_SECONDARY });
    toolkit_draw_text_with_keys(canvas, &(toolkit_text_t){ text, row->x + HINT_ICON_SIZE + HINT_ICON_GAP, row->y, SMALL_TEXT_SIZE,
                                                           TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, row->width - HINT_ICON_SIZE - HINT_ICON_GAP });
}

static void sidebar_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const toolkit_rectangle_t *window) {
    sidebar_background(canvas, window);
    float left = window->x + SIDEBAR_PADDING_X, width = SIDEBAR_WIDTH - 2 * SIDEBAR_PADDING_X;
    brand_draw(canvas, wizard, left + BRAND_INSET, window->y + SIDEBAR_PADDING_TOP);
    float y = window->y + SIDEBAR_PADDING_TOP + BRAND_LOGO_SIZE + BRAND_BOTTOM;
    for (int index = 0; index < SETUP_STEP_COUNT; index++, y += STEP_HEIGHT + STEP_GAP)
        step_draw(canvas, wizard, index, &(toolkit_rectangle_t){ left, y, width, STEP_HEIGHT });
    float hints_top = window->y + window->height - SIDEBAR_PADDING_BOTTOM - HINT_PADDING_TOP - 2 * HINT_ROW_HEIGHT - HINT_ROW_GAP;
    line_draw(canvas, &(toolkit_rectangle_t){ left, hints_top, width, 1 });
    toolkit_rectangle_t row = { left + HINT_INSET, hints_top + HINT_PADDING_TOP, width - 2 * HINT_INSET, HINT_ROW_HEIGHT };
    hint_row(canvas, "ic_fluent_read_aloud_24_regular", "[Ctrl+Alt+R] reads any page aloud", &row);
    row.y += HINT_ROW_HEIGHT + HINT_ROW_GAP;
    hint_row(canvas, "ic_fluent_keyboard_24_regular", "Move with [Tab] and [Enter]", &row);
}

setup_layout_t setup_frame_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard) {
    float width = toolkit_canvas_width(canvas), height = toolkit_canvas_height(canvas);
    toolkit_draw_wallpaper(canvas, &(toolkit_rectangle_t){ 0, 0, width, height });
    toolkit_rectangle_t window = { WINDOW_MARGIN_X, WINDOW_MARGIN_Y, width - 2 * WINDOW_MARGIN_X, height - 2 * WINDOW_MARGIN_Y };
    toolkit_draw_box(canvas, &(toolkit_box_t){ window, WINDOW_RADIUS, WINDOW_FILL, NULL, 0, 0 });
    sidebar_draw(canvas, wizard, &window);
    toolkit_draw_box(canvas, &(toolkit_box_t){ window, WINDOW_RADIUS, 0, NULL, TOOLKIT_COLOR_STROKE_SUBTLE, 1 });
    float main_x = window.x + SIDEBAR_WIDTH, main_width = window.width - SIDEBAR_WIDTH;
    setup_layout_t layout = {
        { main_x + MAIN_PADDING_X, window.y + MAIN_PADDING_TOP, main_width - 2 * MAIN_PADDING_X, window.height - MAIN_PADDING_TOP - FOOTER_HEIGHT - BODY_PADDING_BOTTOM },
        { main_x, window.y + window.height - FOOTER_HEIGHT, main_width, FOOTER_HEIGHT },
    };
    line_draw(canvas, &(toolkit_rectangle_t){ layout.footer.x, layout.footer.y, layout.footer.width - 1, 1 });
    return layout;
}

int setup_footer_draw(toolkit_canvas_t *canvas, const setup_layout_t *layout, const char *note) {
    const toolkit_rectangle_t *footer = &layout->footer;
    float left = footer->x + MAIN_PADDING_X, middle = footer->y + footer->height / 2;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_globe_24_regular", { left, middle - FOOTER_ICON_SIZE / 2, FOOTER_ICON_SIZE, FOOTER_ICON_SIZE },
                                                 TOOLKIT_COLOR_TEXT_SECONDARY });
    float note_x = left + FOOTER_ICON_SIZE + FOOTER_ICON_GAP, next_x = footer->x + footer->width - MAIN_PADDING_X - NEXT_WIDTH;
    toolkit_draw_text(canvas, &(toolkit_text_t){ note, note_x, middle - toolkit_text_line_height(canvas, FOOTER_TEXT_SIZE) / 2, FOOTER_TEXT_SIZE,
                                                 TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, next_x - note_x - MAIN_PADDING_X });
    toolkit_button_t next = { { next_x, middle - NEXT_HEIGHT / 2, NEXT_WIDTH, NEXT_HEIGHT }, "Next", "ic_fluent_arrow_right_24_regular",
                              TOOLKIT_BUTTON_ACCENT, NEXT_TEXT_SIZE, NEXT_RADIUS };
    return toolkit_button(canvas, &next);
}
