/* distribution/desktop/setup_wizard/keyboard/page_keyboard.c — page 3: the keyboard layout, applied at once through keyboard.conf (docs/design/setup-keyboard-mockup.png). */
#include "setup_wizard.h"
#include "keyboard_layouts.h"
#include <ctype.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <string.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define LIST_WIDTH            440.0f
#define COLUMN_GAP            24.0f
#define LIST_RADIUS           8.0f
#define LIST_STROKE           0x0DFFFFFFu
#define LIST_PADDING          6.0f
#define SEARCH_MARGIN         4.0f
#define SEARCH_BOTTOM         8.0f
#define FIELD_HEIGHT          36.0f
#define ROW_HEIGHT            46.0f
#define ROW_GAP               2.0f
#define ROW_RADIUS            6.0f
#define ROW_PADDING_X         14.0f
#define ROW_ICON_SIZE         22.0f
#define ROW_GAP_X             14.0f
#define ROW_TEXT_SIZE         14.0f
#define END_TEXT_SIZE         12.8f
#define CHECK_SIZE            20.0f
#define LAYOUT_GROUP          1
#define LABEL_SIZE            14.0f
#define LABEL_BOTTOM          8.0f
#define TEST_HEIGHT           56.0f
#define TEST_TEXT_SIZE        20.0f
#define DRAWING_TOP           14.0f
#define DRAWING_PADDING       14.0f
#define DRAWING_RADIUS        10.0f
#define DRAWING_FILL          0x47000000u   /* rgba(0, 0, 0, 0.28) */
#define KEY_HEIGHT            40.0f
#define KEY_GAP               6.0f
#define KEY_RADIUS            5.0f
#define KEY_FILL              0x12FFFFFFu
#define KEY_STROKE            0x14FFFFFFu
#define KEY_BOTTOM            3.0f
#define KEY_BOTTOM_FILL       0x59000000u
#define KEY_TEXT_SIZE         14.0f
#define WIDE_TEXT_SIZE        12.0f
#define SPECIAL_STROKE        0x734CC2FFu
#define SPECIAL_TEXT          0xFFA8E2FFu
#define PRESSED_BOTTOM_FILL   0xFF1F7FB0u
#define WIDE_WEIGHT           1.6f
#define SPACE_WEIGHT          6.4f
#define LEGEND_TOP            10.0f
#define LEGEND_GAP            18.0f
#define LEGEND_MARK           14.0f
#define LEGEND_MARK_GAP       8.0f
#define LEGEND_TEXT_SIZE      12.8f
#define HINT_TOP              14.0f
#define HINT_ICON_SIZE        20.0f
#define HINT_GAP              8.0f
#define HINT_TEXT_SIZE        14.0f
#define TEST_CAPACITY         128
#define SEARCH_CAPACITY       64
#define LABEL_CAPACITY        16
#define NAME_CAPACITY         128
#define ROW_LIMIT             64
#define KEYS_PER_ROW          15
#define KEY_ROW_COUNT         5

/* One key of the drawing: a character key shows what the layout types, a wide key its own label. */
typedef struct {
    uint16_t    code;                  /* evdev code; 0 ends the row */
    const char *label;                 /* NULL: the character from the keymap */
    const char *us;                    /* what English (US) types there, for "keys that differ" */
    float       weight;                /* flex share: 1, 1.6 or 6.4 */
} key_t;

#define CHARACTER(code, us) { code, NULL, us, 1.0f }
#define WIDE(code, label)   { code, label, NULL, WIDE_WEIGHT }

static const key_t key_rows[KEY_ROW_COUNT][KEYS_PER_ROW] = {
    { CHARACTER(KEY_GRAVE, "`"), CHARACTER(KEY_1, "1"), CHARACTER(KEY_2, "2"), CHARACTER(KEY_3, "3"), CHARACTER(KEY_4, "4"), CHARACTER(KEY_5, "5"),
      CHARACTER(KEY_6, "6"), CHARACTER(KEY_7, "7"), CHARACTER(KEY_8, "8"), CHARACTER(KEY_9, "9"), CHARACTER(KEY_0, "0"), CHARACTER(KEY_MINUS, "-"),
      CHARACTER(KEY_EQUAL, "="), WIDE(KEY_BACKSPACE, "⌫") },
    { WIDE(KEY_TAB, "Tab"), CHARACTER(KEY_Q, "q"), CHARACTER(KEY_W, "w"), CHARACTER(KEY_E, "e"), CHARACTER(KEY_R, "r"), CHARACTER(KEY_T, "t"),
      CHARACTER(KEY_Y, "y"), CHARACTER(KEY_U, "u"), CHARACTER(KEY_I, "i"), CHARACTER(KEY_O, "o"), CHARACTER(KEY_P, "p"), CHARACTER(KEY_LEFTBRACE, "["),
      CHARACTER(KEY_RIGHTBRACE, "]") },
    { WIDE(KEY_CAPSLOCK, "Caps"), CHARACTER(KEY_A, "a"), CHARACTER(KEY_S, "s"), CHARACTER(KEY_D, "d"), CHARACTER(KEY_F, "f"), CHARACTER(KEY_G, "g"),
      CHARACTER(KEY_H, "h"), CHARACTER(KEY_J, "j"), CHARACTER(KEY_K, "k"), CHARACTER(KEY_L, "l"), CHARACTER(KEY_SEMICOLON, ";"),
      CHARACTER(KEY_APOSTROPHE, "'"), CHARACTER(KEY_BACKSLASH, "\\"), WIDE(KEY_ENTER, "Enter") },
    { WIDE(KEY_LEFTSHIFT, "Shift"), CHARACTER(KEY_102ND, "<"), CHARACTER(KEY_Z, "z"), CHARACTER(KEY_X, "x"), CHARACTER(KEY_C, "c"), CHARACTER(KEY_V, "v"),
      CHARACTER(KEY_B, "b"), CHARACTER(KEY_N, "n"), CHARACTER(KEY_M, "m"), CHARACTER(KEY_COMMA, ","), CHARACTER(KEY_DOT, "."), CHARACTER(KEY_SLASH, "/"),
      WIDE(KEY_RIGHTSHIFT, "Shift") },
    { WIDE(KEY_LEFTCTRL, "Ctrl"), WIDE(KEY_LEFTALT, "Alt"), { KEY_SPACE, "", NULL, SPACE_WEIGHT }, WIDE(KEY_RIGHTALT, "AltGr"), WIDE(KEY_RIGHTCTRL, "Ctrl") },
};

typedef struct {
    char           test[TEST_CAPACITY];
    char           search[SEARCH_CAPACITY];
    setup_scroll_t list_scroll, page_scroll;
    int            choosing_second;      /* "Add a second layout": the list picks the layout Win+Space switches to */
} keyboard_page_t;

static keyboard_page_t page_state;

typedef struct {
    toolkit_canvas_t *canvas;
    setup_wizard_t   *wizard;
} page_t;

static void keyboard_enter(setup_wizard_t *wizard) {
    (void)wizard;
    setup_keyboard_layouts_load();
    page_state.search[0] = 0;
    page_state.choosing_second = 0;
}

/* Writes keyboard.conf at once: the compositor follows it and the test field types with the new layout. */
static void layout_choose(setup_wizard_t *wizard, const char *name) {
    setup_answers_t *answers = &wizard->answers;
    if (page_state.choosing_second) {
        if (strcmp(name, answers->keyboard_layout)) snprintf(answers->keyboard_second_layout, sizeof(answers->keyboard_second_layout), "%s", name);
        page_state.choosing_second = 0;
    } else {
        snprintf(answers->keyboard_layout, sizeof(answers->keyboard_layout), "%s", name);
        if (!strcmp(name, answers->keyboard_second_layout)) answers->keyboard_second_layout[0] = 0;
    }
    setup_answers_save(answers);
}

static int layout_matches(const setup_keyboard_layout_t *layout, const char *search) {
    return !search[0] || strcasestr(layout->title, search) || strcasestr(layout->name, search) || strcasestr(layout->letters, search);
}

static void row_draw(const page_t *page, const setup_keyboard_layout_t *layout, const toolkit_rectangle_t *row) {
    toolkit_canvas_t *canvas = page->canvas;
    const setup_answers_t *answers = &page->wizard->answers;
    const char *current = page_state.choosing_second ? answers->keyboard_second_layout : answers->keyboard_layout;
    int chosen = !strcmp(layout->name, current), second = !page_state.choosing_second && !strcmp(layout->name, answers->keyboard_second_layout);
    char name[NAME_CAPACITY];
    snprintf(name, sizeof(name), "%s%s%s", layout->title, layout->letters[0] ? ", " : "", layout->letters);
    toolkit_next(canvas, &(toolkit_next_t){ .name = name, .first_focus = chosen });
    uint32_t state = toolkit_card(canvas, &(toolkit_card_t){ *row, TOOLKIT_CARD_ROW, chosen, LAYOUT_GROUP, ROW_RADIUS, 0 });
    if (state & TOOLKIT_ACTIVATED) layout_choose(page->wizard, layout->name);
    float middle = row->y + row->height / 2, x = row->x + ROW_PADDING_X;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_keyboard_24_regular", { x, middle - ROW_ICON_SIZE / 2, ROW_ICON_SIZE, ROW_ICON_SIZE }, TOOLKIT_COLOR_TEXT_PRIMARY });
    x += ROW_ICON_SIZE + ROW_GAP_X;
    float end = row->x + row->width - ROW_PADDING_X;
    if (chosen) {
        end -= CHECK_SIZE;
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_checkmark_20_regular", { end, middle - CHECK_SIZE / 2, CHECK_SIZE, CHECK_SIZE }, TOOLKIT_COLOR_ACCENT });
        end -= ROW_GAP_X;
    }
    const char *tag = second ? "Second layout" : layout->letters;
    toolkit_text_t end_text = { tag, 0, middle - toolkit_text_line_height(canvas, END_TEXT_SIZE) / 2, END_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR,
                                second ? TOOLKIT_COLOR_ACCENT : TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
    if (tag[0]) {
        end_text.x = end - toolkit_text_width(canvas, &end_text);
        toolkit_draw_text(canvas, &end_text);
        end = end_text.x - ROW_GAP_X;
    }
    toolkit_text_t title = { layout->title, x, 0, ROW_TEXT_SIZE, TOOLKIT_WEIGHT_MEDIUM, TOOLKIT_COLOR_TEXT_PRIMARY, end - x };
    title.y = middle - toolkit_text_height(canvas, &title) / 2;
    toolkit_draw_text(canvas, &title);
}

/* The .choice-list: the search field and the layouts that match it, scrolled inside the list. */
static void list_draw(const page_t *page, const toolkit_rectangle_t *area) {
    toolkit_canvas_t *canvas = page->canvas;
    toolkit_draw_box(canvas, &(toolkit_box_t){ *area, LIST_RADIUS, TOOLKIT_COLOR_CARD, NULL, LIST_STROKE, 1 });
    float x = area->x + LIST_PADDING, width = area->width - 2 * LIST_PADDING, y = area->y + LIST_PADDING + SEARCH_MARGIN;
    toolkit_next(canvas, &(toolkit_next_t){ .name = page_state.choosing_second ? "Search for the second layout" : "Search layouts" });
    toolkit_text_field(canvas, &(toolkit_text_field_t){ { x + SEARCH_MARGIN, y, width - 2 * SEARCH_MARGIN, FIELD_HEIGHT }, page_state.search, SEARCH_CAPACITY,
                                                        page_state.choosing_second ? "Search for the second layout" : "Search layouts",
                                                        "ic_fluent_search_20_regular", 0 });
    y += FIELD_HEIGHT + SEARCH_BOTTOM;
    toolkit_rectangle_t rows = { x, y, width, area->y + area->height - LIST_PADDING - y };
    float row_y = setup_scroll_begin(canvas, &page_state.list_scroll, &rows);
    for (int index = 0; index < setup_keyboard_layouts_load(); index++) {
        const setup_keyboard_layout_t *layout = setup_keyboard_layout_at(index);
        if (!layout_matches(layout, page_state.search)) continue;
        row_draw(page, layout, &(toolkit_rectangle_t){ x, row_y, width, ROW_HEIGHT });
        row_y += ROW_HEIGHT + ROW_GAP;
    }
    setup_scroll_end(canvas, &page_state.list_scroll, &rows, row_y - ROW_GAP);
}

static int key_label(toolkit_canvas_t *canvas, const key_t *key, char label[LABEL_CAPACITY]) {
    if (key->label) { snprintf(label, LABEL_CAPACITY, "%s", key->label); return 0; }
    int letter = toolkit_key_label(canvas, key->code, label, LABEL_CAPACITY);
    int differs = letter && strcmp(label, key->us);   /* letters that moved or that English (US) does not have */
    if (letter && !label[1]) label[0] = (char)toupper((unsigned char)label[0]);
    return differs;
}

static void key_draw(toolkit_canvas_t *canvas, const key_t *key, const toolkit_rectangle_t *area) {
    char label[LABEL_CAPACITY];
    int special = key_label(canvas, key, label), pressed = toolkit_last_key(canvas) == key->code;
    toolkit_color_t fill = pressed ? TOOLKIT_COLOR_ACCENT : special ? TOOLKIT_COLOR_ACCENT_TINT : KEY_FILL;
    toolkit_color_t text = pressed ? TOOLKIT_COLOR_TEXT_ON_ACCENT : special ? SPECIAL_TEXT : key->label ? TOOLKIT_COLOR_TEXT_SECONDARY : TOOLKIT_COLOR_TEXT_PRIMARY;
    toolkit_draw_box(canvas, &(toolkit_box_t){ *area, KEY_RADIUS, pressed ? PRESSED_BOTTOM_FILL : KEY_BOTTOM_FILL, NULL, 0, 0 });
    toolkit_draw_box(canvas, &(toolkit_box_t){ { area->x, area->y, area->width, area->height - KEY_BOTTOM }, KEY_RADIUS, fill, NULL,
                                               special ? SPECIAL_STROKE : KEY_STROKE, 1 });
    float size = key->label ? WIDE_TEXT_SIZE : KEY_TEXT_SIZE;
    toolkit_text_t label_text = { label, 0, area->y + (area->height - KEY_BOTTOM - toolkit_text_line_height(canvas, size)) / 2, size, TOOLKIT_WEIGHT_MEDIUM, text, 0 };
    label_text.x = area->x + (area->width - toolkit_text_width(canvas, &label_text)) / 2;
    toolkit_draw_text(canvas, &label_text);
}

static void key_row_draw(toolkit_canvas_t *canvas, const key_t *row, const toolkit_rectangle_t *area) {
    float weights = 0;
    int count = 0;
    for (; count < KEYS_PER_ROW && row[count].code; count++) weights += row[count].weight;
    float unit = (area->width - (count - 1) * KEY_GAP) / weights, x = area->x;
    for (int index = 0; index < count; index++) {
        float width = unit * row[index].weight;
        key_draw(canvas, &row[index], &(toolkit_rectangle_t){ x, area->y, width, area->height });
        x += width + KEY_GAP;
    }
}

/* The .keyboard-drawing: the keys of the current layout, the ones that differ from English (US) tinted; returns its height. */
static float drawing_draw(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area) {
    float height = 2 * DRAWING_PADDING + KEY_ROW_COUNT * KEY_HEIGHT + (KEY_ROW_COUNT - 1) * KEY_GAP;
    toolkit_draw_box(canvas, &(toolkit_box_t){ { area->x, area->y, area->width, height }, DRAWING_RADIUS, DRAWING_FILL, NULL, TOOLKIT_COLOR_STROKE_SUBTLE, 1 });
    for (int row = 0; row < KEY_ROW_COUNT; row++)
        key_row_draw(canvas, key_rows[row], &(toolkit_rectangle_t){ area->x + DRAWING_PADDING, area->y + DRAWING_PADDING + row * (KEY_HEIGHT + KEY_GAP),
                                                                    area->width - 2 * DRAWING_PADDING, KEY_HEIGHT });
    return height;
}

static float legend_item(toolkit_canvas_t *canvas, const char *text, toolkit_color_t mark, const toolkit_rectangle_t *area) {
    float line = toolkit_text_line_height(canvas, LEGEND_TEXT_SIZE);
    toolkit_draw_box(canvas, &(toolkit_box_t){ { area->x, area->y + (line - LEGEND_MARK) / 2, LEGEND_MARK, LEGEND_MARK }, 3, mark, NULL, SPECIAL_STROKE, 1 });
    toolkit_text_t label = { text, area->x + LEGEND_MARK + LEGEND_MARK_GAP, area->y, LEGEND_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
    toolkit_draw_text(canvas, &label);
    return LEGEND_MARK + LEGEND_MARK_GAP + toolkit_text_width(canvas, &label);
}

/* "Add a second layout · switch layouts with Win + Space", or the second layout with a Remove link. */
static float second_layout_draw(const page_t *page, const toolkit_rectangle_t *area) {
    toolkit_canvas_t *canvas = page->canvas;
    setup_answers_t *answers = &page->wizard->answers;
    int has_second = answers->keyboard_second_layout[0] != 0;
    float line = toolkit_text_line_height(canvas, HINT_TEXT_SIZE), x = area->x;
    char link[NAME_CAPACITY];
    if (has_second) snprintf(link, sizeof(link), "Remove %s", setup_keyboard_layout_title(answers->keyboard_second_layout));
    else snprintf(link, sizeof(link), page_state.choosing_second ? "Pick it in the list, or cancel" : "Add a second layout");
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ has_second ? "ic_fluent_dismiss_16_regular" : "ic_fluent_add_20_regular",
                                                 { x, area->y + (line - HINT_ICON_SIZE) / 2, HINT_ICON_SIZE, HINT_ICON_SIZE }, TOOLKIT_COLOR_TEXT_SECONDARY });
    x += HINT_ICON_SIZE + HINT_GAP;
    toolkit_text_t text = { link, x, area->y, HINT_TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_ACCENT, 0 };
    float width = toolkit_text_width(canvas, &text);
    toolkit_next(canvas, &(toolkit_next_t){ .name = link });
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ { x, area->y, width, line }, TOOLKIT_REGION_FOCUSABLE, NULL, 0 });
    if (state & TOOLKIT_ACTIVATED) {
        if (has_second) { answers->keyboard_second_layout[0] = 0; setup_answers_save(answers); }
        else page_state.choosing_second = !page_state.choosing_second;
    }
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, &(toolkit_rectangle_t){ x, area->y, width, line }, 2);
    toolkit_draw_text(canvas, &text);
    toolkit_text_t keys = { "· switch layouts with [Win]+[Space]", x + width + HINT_GAP, area->y, HINT_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR,
                            TOOLKIT_COLOR_TEXT_SECONDARY, area->x + area->width - x - width - HINT_GAP };
    if (toolkit_text_with_keys_width(canvas, &keys) <= keys.maximum_width) return toolkit_draw_text_with_keys(canvas, &keys);
    keys = (toolkit_text_t){ "Switch layouts with [Win]+[Space]", x, area->y + line + HINT_GAP, HINT_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR,
                             TOOLKIT_COLOR_TEXT_SECONDARY, area->x + area->width - x };   /* too narrow: on its own line */
    return line + HINT_GAP + toolkit_draw_text_with_keys(canvas, &keys);
}

/* Returns the bottom of the column. */
static float test_column_draw(const page_t *page, const toolkit_rectangle_t *column) {
    toolkit_canvas_t *canvas = page->canvas;
    float y = column->y;
    y += toolkit_draw_text(canvas, &(toolkit_text_t){ "Type here to test", column->x, y, LABEL_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 }) + LABEL_BOTTOM;
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Type here to test", .first_focus = 1 });
    toolkit_text_field(canvas, &(toolkit_text_field_t){ { column->x, y, column->width, TEST_HEIGHT }, page_state.test, TEST_CAPACITY, "Type a few letters", NULL,
                                                        TEST_TEXT_SIZE });
    y += TEST_HEIGHT + DRAWING_TOP;
    y += drawing_draw(canvas, &(toolkit_rectangle_t){ column->x, y, column->width, 0 }) + LEGEND_TOP;
    char legend[NAME_CAPACITY];
    snprintf(legend, sizeof(legend), "Keys that differ from %s", setup_keyboard_layout_title("us"));
    float x = column->x + legend_item(canvas, legend, TOOLKIT_COLOR_ACCENT_TINT, &(toolkit_rectangle_t){ column->x, y, 0, 0 }) + LEGEND_GAP;
    legend_item(canvas, "Last key pressed", TOOLKIT_COLOR_ACCENT, &(toolkit_rectangle_t){ x, y, 0, 0 });
    y += toolkit_text_line_height(canvas, LEGEND_TEXT_SIZE) + HINT_TOP;
    return y + second_layout_draw(page, &(toolkit_rectangle_t){ column->x, y, column->width, 0 });
}

static void keyboard_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout) {
    const toolkit_rectangle_t *body = &layout->body;
    page_t page = { canvas, wizard };
    static float column_height;   /* the test column's height from the last frame: the list, drawn first for the Tab order, is as tall */
    float top = setup_scroll_begin(canvas, &page_state.page_scroll, body);
    float list_height = body->height > column_height ? body->height : column_height;
    list_draw(&page, &(toolkit_rectangle_t){ body->x, top, LIST_WIDTH, list_height });
    float height = test_column_draw(&page, &(toolkit_rectangle_t){ body->x + LIST_WIDTH + COLUMN_GAP, top, body->width - LIST_WIDTH - COLUMN_GAP, 0 }) - top;
    if (height != column_height) toolkit_redraw_after(canvas, 0);
    column_height = height;
    setup_scroll_end(canvas, &page_state.page_scroll, body, top + list_height);
}

static int keyboard_key(setup_wizard_t *wizard, const toolkit_key_t *key) {
    (void)wizard;
    if (key->keysym != XKB_KEY_Escape || !page_state.choosing_second) return 0;
    page_state.choosing_second = 0;
    return 1;
}

const setup_page_t setup_page_keyboard = {
    .title = "Choose your keyboard layout",
    .lead = "Pick the layout printed on your keys, then type a few letters to check it.",
    .draw = keyboard_draw,
    .key = keyboard_key,
    .enter = keyboard_enter,
};
