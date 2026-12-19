/* distribution/desktop/setup_wizard/accessibility/page_accessibility.c — page 2: text size, read aloud, high contrast (docs/design/setup-accessibility-mockup.png). */
#include "setup_wizard.h"
#include "clock/clock_settings.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define COLUMN_GAP             24.0f
#define LABEL_SIZE             14.0f
#define LABEL_ICON_SIZE        22.0f
#define LABEL_ICON_GAP         8.0f
#define LABEL_BOTTOM           8.0f
#define SIZE_GROUP             1
#define VOICE_GROUP            2
#define SIZE_OPTION_HEIGHT     132.0f
#define SIZE_OPTION_GAP        10.0f
#define SIZE_OPTION_RADIUS     8.0f
#define SIZE_RADIO_INSET       12.0f
#define RADIO_SIZE             20.0f
#define SIZE_SAMPLE_TOP        22.0f
#define SIZE_PADDING_BOTTOM    14.0f
#define SIZE_TEXT_GAP          4.0f
#define TITLE_SIZE             14.0f
#define DETAIL_SIZE            12.8f
#define PREVIEW_TOP            14.0f
#define PREVIEW_HEIGHT         222.0f
#define PREVIEW_RADIUS         8.0f
#define PREVIEW_WINDOW_INSET_X 24.0f
#define PREVIEW_WINDOW_TOP     22.0f
#define PREVIEW_WINDOW_HEIGHT  116.0f
#define PREVIEW_WINDOW_FILL    0xDB202020u   /* --surface-mica */
#define PREVIEW_PADDING_X      20.0f
#define PREVIEW_GAP            18.0f
#define PREVIEW_ICON_SIZE      40.0f
#define PREVIEW_ICON_GAP       12.0f
#define PREVIEW_TITLE_SIZE     20.0f
#define PREVIEW_PILL_SIZE      12.0f
#define PREVIEW_PILL_INSET_X   12.0f
#define PREVIEW_PILL_TOP       10.0f
#define PREVIEW_PILL_PADDING_X 10.0f
#define PREVIEW_PILL_PADDING_Y 3.0f
#define PREVIEW_PILL_FILL      0x66000000u
#define TASKBAR_HEIGHT         56.0f
#define TASKBAR_FILL           0xB826262Au   /* --surface-acrylic */
#define TASKBAR_ICON_SIZE      32.0f
#define TASKBAR_GAP            14.0f
#define TASKBAR_CLOCK_SIZE     13.0f
#define TASKBAR_CLOCK_INSET    8.0f
#define HINT_TOP               10.0f
#define VOICE_PADDING_X        18.0f
#define VOICE_PADDING_Y        16.0f
#define VOICE_GAP              12.0f
#define VOICE_RADIUS           8.0f
#define VOICE_STROKE           0x0DFFFFFFu
#define HEADER_ICON_SIZE       26.0f
#define HEADER_GAP             14.0f
#define TOGGLE_WIDTH           78.0f
#define TOGGLE_HEIGHT          40.0f
#define VOICE_ROW_HEIGHT       50.0f
#define VOICE_ROW_GAP          2.0f
#define VOICE_ROW_RADIUS       6.0f
#define VOICE_ROW_PADDING_X    12.0f
#define VOICE_ROW_ITEM_GAP     12.0f
#define PLAY_SIZE              34.0f
#define INLINE_ROW_HEIGHT      44.0f
#define INLINE_ROW_PADDING_TOP 8.0f
#define SPEED_MINIMUM          0.5f
#define SPEED_MAXIMUM          2.0f
#define SPEED_STEP             0.1f
#define TEST_BUTTON_WIDTH      158.0f
#define TEST_BUTTON_HEIGHT     44.0f
#define TEXT_CAPACITY          128
#define LANGUAGE_CAPACITY      16
#define SECONDS_PER_MINUTE     60
#define MILLISECONDS           1000
#define SETTINGS_TOP           12.0f

typedef struct {
    const char *title, *detail;
    float       sample_size;
} size_option_t;

static const size_option_t size_options[] = {
    [SETUP_TEXT_SIZE_STANDARD]    = { "Standard", "100%", 28.0f },
    [SETUP_TEXT_SIZE_LARGE]       = { "Large", "125% · recommended", 36.0f },
    [SETUP_TEXT_SIZE_EXTRA_LARGE] = { "Extra large", "150%", 44.0f },
};

#define SIZE_OPTION_COUNT ((int)(sizeof(size_options) / sizeof(size_options[0])))

const setup_voice_option_t setup_voices[SETUP_VOICE_COUNT] = {
    [SETUP_VOICE_CALM]   = { "Anna", "Female · calm", "f1" },
    [SETUP_VOICE_BRIGHT] = { "Berta", "Female · bright", "f5" },
    [SETUP_VOICE_DEEP]   = { "Imre", "Male · deep", "m4" },
};

static const char *const taskbar_icons[] = {
    "ic_fluent_document_folder_24_color", "ic_fluent_globe_24_color", "ic_fluent_trophy_48_color", "ic_fluent_settings_48_color",
};

#define TASKBAR_ICON_COUNT ((int)(sizeof(taskbar_icons) / sizeof(taskbar_icons[0])))

static const char *const preview_icons[] = { "ic_fluent_document_folder_24_color", "ic_fluent_globe_24_color", "ic_fluent_settings_48_color" };

#define PREVIEW_ICON_COUNT ((int)(sizeof(preview_icons) / sizeof(preview_icons[0])))

/* One switch card under the voice card. */
typedef struct {
    setup_card_t          card;
    int                  *on;
    setup_card_position_t position;
} setting_t;

typedef struct {
    toolkit_canvas_t *canvas;
    setup_wizard_t   *wizard;
} page_t;

static void voice_language(const setup_answers_t *answers, char *language, size_t capacity) {
    const char *locale = setup_languages[answers->language].locale;
    int length = (int)strcspn(locale, "_");
    if (strcmp(locale, "en_US") && strcmp(locale, "pt_BR")) { snprintf(language, capacity, "%.*s", length, locale); return; }
    snprintf(language, capacity, "%.*s-%c%c", length, locale, tolower((unsigned char)locale[length + 1]), tolower((unsigned char)locale[length + 2]));
}

void setup_accessibility_apply(setup_wizard_t *wizard) {
    const setup_accessibility_t *accessibility = &wizard->answers.accessibility;
    char language[LANGUAGE_CAPACITY];
    voice_language(&wizard->answers, language, sizeof(language));
    toolkit_window_set_scale(wizard->window, setup_answers_scale(&wizard->answers));
    toolkit_window_set_high_contrast(wizard->window, accessibility->high_contrast);
    toolkit_window_set_voice(wizard->window, &(toolkit_voice_t){ language, setup_voices[accessibility->voice].variant, accessibility->speed,
                                                                 accessibility->read_aloud });
}

static void voice_sample(const setup_wizard_t *wizard, setup_voice_t voice) {
    char text[TEXT_CAPACITY];
    int hungarian = !strncmp(setup_languages[wizard->answers.language].locale, "hu", 2);
    snprintf(text, sizeof(text), hungarian ? "Szia! Ez %s hangja." : "Hello! This is the voice of %s.", setup_voices[voice].name);
    toolkit_speak(wizard->window, &(toolkit_speech_t){ text, NULL, setup_voices[voice].variant });
}

static float label_draw(toolkit_canvas_t *canvas, const char *text, float x, float y) {
    float line = toolkit_text_line_height(canvas, LABEL_SIZE);
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_text_font_size_24_regular", { x, y + (line - LABEL_ICON_SIZE) / 2, LABEL_ICON_SIZE, LABEL_ICON_SIZE },
                                                 TOOLKIT_COLOR_TEXT_PRIMARY });
    toolkit_draw_text(canvas, &(toolkit_text_t){ text, x + LABEL_ICON_SIZE + LABEL_ICON_GAP, y, LABEL_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
    return line + LABEL_BOTTOM;
}

static void text_centred(toolkit_canvas_t *canvas, toolkit_text_t text, const toolkit_rectangle_t *area) {
    text.x = area->x + (area->width - toolkit_text_width(canvas, &text)) / 2;
    toolkit_draw_text(canvas, &text);
}

static void size_option_draw(const page_t *page, int index, const toolkit_rectangle_t *area) {
    toolkit_canvas_t *canvas = page->canvas;
    setup_answers_t *answers = &page->wizard->answers;
    const size_option_t *option = &size_options[index];
    int chosen = (int)answers->text_size == index;
    char name[TEXT_CAPACITY];
    snprintf(name, sizeof(name), "%s text, %s", option->title, option->detail);
    toolkit_next(canvas, &(toolkit_next_t){ .name = name });
    uint32_t state = toolkit_card(canvas, &(toolkit_card_t){ *area, TOOLKIT_CARD_CHOICE, chosen, SIZE_GROUP, SIZE_OPTION_RADIUS, 0 });
    if ((state & TOOLKIT_ACTIVATED) && !chosen) {
        answers->text_size = (setup_text_size_t)index;
        setup_accessibility_apply(page->wizard);
    }
    toolkit_draw_radio(canvas, &(toolkit_mark_t){ { area->x + SIZE_RADIO_INSET, area->y + SIZE_RADIO_INSET, RADIO_SIZE, RADIO_SIZE }, chosen, 0 });
    text_centred(canvas, (toolkit_text_t){ "Aa", 0, area->y + SIZE_SAMPLE_TOP, option->sample_size, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 }, area);
    float inner = area->width - 2 * SIZE_RADIO_INSET, centre = area->x + area->width / 2;
    toolkit_text_t title = { option->title, 0, 0, TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, inner };
    toolkit_text_t detail = { option->detail, 0, 0, DETAIL_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, inner };
    detail.y = area->y + area->height - SIZE_PADDING_BOTTOM - toolkit_text_height(canvas, &detail);
    title.y = detail.y - SIZE_TEXT_GAP - toolkit_text_height(canvas, &title);
    setup_centred_text(canvas, title, centre);
    setup_centred_text(canvas, detail, centre);
}

static void preview_window_draw(const page_t *page, const toolkit_rectangle_t *area) {
    toolkit_canvas_t *canvas = page->canvas;
    const setup_answers_t *answers = &page->wizard->answers;
    toolkit_draw_box(canvas, &(toolkit_box_t){ *area, PREVIEW_RADIUS, PREVIEW_WINDOW_FILL, NULL, TOOLKIT_COLOR_STROKE_SUBTLE, 1 });
    float x = area->x + PREVIEW_PADDING_X, middle = area->y + area->height / 2;
    for (int index = 0; index < PREVIEW_ICON_COUNT; index++, x += PREVIEW_ICON_SIZE + PREVIEW_ICON_GAP)
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ preview_icons[index], { x, middle - PREVIEW_ICON_SIZE / 2, PREVIEW_ICON_SIZE, PREVIEW_ICON_SIZE }, 0 });
    x += PREVIEW_GAP - PREVIEW_ICON_GAP;
    char detail[TEXT_CAPACITY];
    snprintf(detail, sizeof(detail), "%s text is easier to read.", size_options[answers->text_size].title);
    int hungarian = !strncmp(setup_languages[answers->language].locale, "hu", 2);
    toolkit_text_t title = { hungarian ? "Árvíztűrő tükörfúrógép" : "The quick brown fox jumps", x, 0, PREVIEW_TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD,
                             TOOLKIT_COLOR_TEXT_PRIMARY, area->x + area->width - PREVIEW_PADDING_X - x };
    toolkit_text_t text = { detail, x, 0, TITLE_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, title.maximum_width };
    float title_height = toolkit_text_height(canvas, &title);
    title.y = middle - (title_height + toolkit_text_height(canvas, &text)) / 2;
    text.y = title.y + title_height;
    toolkit_draw_text(canvas, &title);
    toolkit_draw_text(canvas, &text);
}

static void preview_clock_draw(const page_t *page, const toolkit_rectangle_t *taskbar) {
    const setup_answers_t *answers = &page->wizard->answers;
    time_t now = time(NULL);
    struct tm local;
    char clock[SETUP_TIME_TEXT_CAPACITY], date[SETUP_TIME_TEXT_CAPACITY];
    setup_local_time(answers->time_zone, now, &local);
    setup_time_text(&local, answers->clock_24_hour, 0, clock, sizeof(clock));
    setup_short_date_text(&local, answers->date_format, date, sizeof(date));
    float line = toolkit_text_line_height(page->canvas, TASKBAR_CLOCK_SIZE), y = taskbar->y + (taskbar->height - 2 * line) / 2;
    toolkit_text_t text = { clock, 0, y, TASKBAR_CLOCK_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    float right = taskbar->x + taskbar->width - TASKBAR_CLOCK_INSET;
    text.x = right - toolkit_text_width(page->canvas, &text);
    toolkit_draw_text(page->canvas, &text);
    text.text = date;
    text.y += line;
    text.x = right - toolkit_text_width(page->canvas, &text);
    toolkit_draw_text(page->canvas, &text);
    toolkit_redraw_after(page->canvas, (int)(SECONDS_PER_MINUTE - now % SECONDS_PER_MINUTE) * MILLISECONDS);
}

static void preview_taskbar_draw(const page_t *page, const toolkit_rectangle_t *taskbar) {
    toolkit_canvas_t *canvas = page->canvas;
    toolkit_draw_box(canvas, &(toolkit_box_t){ *taskbar, 0, TASKBAR_FILL, NULL, 0, 0 });
    toolkit_draw_box(canvas, &(toolkit_box_t){ { taskbar->x, taskbar->y, taskbar->width, 1 }, 0, TOOLKIT_COLOR_STROKE_SUBTLE, NULL, 0, 0 });
    float width = (TASKBAR_ICON_COUNT + 1) * TASKBAR_ICON_SIZE + TASKBAR_ICON_COUNT * TASKBAR_GAP;
    float x = taskbar->x + (taskbar->width - width) / 2, y = taskbar->y + (taskbar->height - TASKBAR_ICON_SIZE) / 2;
    toolkit_draw_image(canvas, page->wizard->logo, &(toolkit_rectangle_t){ x, y, TASKBAR_ICON_SIZE, TASKBAR_ICON_SIZE });
    for (int index = 0; index < TASKBAR_ICON_COUNT; index++) {
        x += TASKBAR_ICON_SIZE + TASKBAR_GAP;
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ taskbar_icons[index], { x, y, TASKBAR_ICON_SIZE, TASKBAR_ICON_SIZE }, 0 });
    }
    preview_clock_draw(page, taskbar);
}

/* .size-preview: the wallpaper with a window and a taskbar drawn at the size the whole page already uses. */
static float preview_draw(const page_t *page, const toolkit_rectangle_t *area) {
    toolkit_canvas_t *canvas = page->canvas;
    toolkit_rectangle_t preview = { area->x, area->y, area->width, PREVIEW_HEIGHT };
    toolkit_draw_wallpaper(canvas, &preview);
    preview_window_draw(page, &(toolkit_rectangle_t){ preview.x + PREVIEW_WINDOW_INSET_X, preview.y + PREVIEW_WINDOW_TOP,
                                                      preview.width - 2 * PREVIEW_WINDOW_INSET_X, PREVIEW_WINDOW_HEIGHT });
    preview_taskbar_draw(page, &(toolkit_rectangle_t){ preview.x, preview.y + preview.height - TASKBAR_HEIGHT, preview.width, TASKBAR_HEIGHT });
    char label[TEXT_CAPACITY];
    snprintf(label, sizeof(label), "Live preview · %s", size_options[page->wizard->answers.text_size].title);
    toolkit_text_t text = { label, 0, preview.y + PREVIEW_PILL_TOP + PREVIEW_PILL_PADDING_Y, PREVIEW_PILL_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
    float width = toolkit_text_width(canvas, &text) + 2 * PREVIEW_PILL_PADDING_X, height = toolkit_text_line_height(canvas, PREVIEW_PILL_SIZE) + 2 * PREVIEW_PILL_PADDING_Y;
    float pill_x = preview.x + preview.width - PREVIEW_PILL_INSET_X - width;
    toolkit_draw_box(canvas, &(toolkit_box_t){ { pill_x, preview.y + PREVIEW_PILL_TOP, width, height }, height / 2, PREVIEW_PILL_FILL, NULL, 0, 0 });
    text.x = pill_x + PREVIEW_PILL_PADDING_X;
    toolkit_draw_text(canvas, &text);
    toolkit_draw_box(canvas, &(toolkit_box_t){ preview, PREVIEW_RADIUS, 0, NULL, TOOLKIT_COLOR_STROKE_SUBTLE, 1 });
    return PREVIEW_HEIGHT;
}

/* Returns the bottom of the column. */
static float size_column_draw(const page_t *page, const toolkit_rectangle_t *column) {
    float y = column->y + label_draw(page->canvas, "Text and icon size", column->x, column->y);
    float width = (column->width - (SIZE_OPTION_COUNT - 1) * SIZE_OPTION_GAP) / SIZE_OPTION_COUNT;
    for (int index = 0; index < SIZE_OPTION_COUNT; index++)
        size_option_draw(page, index, &(toolkit_rectangle_t){ column->x + index * (width + SIZE_OPTION_GAP), y, width, SIZE_OPTION_HEIGHT });
    y += SIZE_OPTION_HEIGHT + PREVIEW_TOP;
    y += preview_draw(page, &(toolkit_rectangle_t){ column->x, y, column->width, 0 }) + HINT_TOP;
    return y + setup_hint_draw(page->canvas, "ic_fluent_info_20_regular", "This page already uses the size you pick. Change it any time in Settings → Accessibility.",
                               &(toolkit_rectangle_t){ column->x, y, column->width, 0 });
}

/* .voice-card-header: icon, title and description, the On/Off switch; returns its height. */
static float voice_header_draw(const page_t *page, const toolkit_rectangle_t *area) {
    toolkit_canvas_t *canvas = page->canvas;
    setup_accessibility_t *accessibility = &page->wizard->answers.accessibility;
    float text_x = area->x + HEADER_ICON_SIZE + HEADER_GAP, text_width = area->width - HEADER_ICON_SIZE - 2 * HEADER_GAP - TOGGLE_WIDTH;
    toolkit_text_t title = { "Read aloud", text_x, area->y, TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, text_width };
    toolkit_text_t detail = { "Reads buttons, menus and selected text with a natural voice", text_x, 0, DETAIL_SIZE, TOOLKIT_WEIGHT_REGULAR,
                              TOOLKIT_COLOR_TEXT_SECONDARY, text_width };
    float title_height = toolkit_text_height(canvas, &title), height = title_height + toolkit_text_height(canvas, &detail);
    if (height < TOGGLE_HEIGHT) height = TOGGLE_HEIGHT;
    float middle = area->y + height / 2;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_read_aloud_24_regular", { area->x, middle - HEADER_ICON_SIZE / 2, HEADER_ICON_SIZE, HEADER_ICON_SIZE },
                                                 TOOLKIT_COLOR_TEXT_PRIMARY });
    title.y = middle - (title_height + toolkit_text_height(canvas, &detail)) / 2;
    detail.y = title.y + title_height;
    toolkit_draw_text(canvas, &title);
    toolkit_draw_text(canvas, &detail);
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Read aloud" });
    if (toolkit_toggle(canvas, &(toolkit_toggle_t){ { area->x + area->width - TOGGLE_WIDTH, middle - TOGGLE_HEIGHT / 2, TOGGLE_WIDTH, TOGGLE_HEIGHT },
                                                    &accessibility->read_aloud, 0 }))
        setup_accessibility_apply(page->wizard);
    return height;
}

static void voice_row_draw(const page_t *page, setup_voice_t voice, const toolkit_rectangle_t *row) {
    toolkit_canvas_t *canvas = page->canvas;
    setup_accessibility_t *accessibility = &page->wizard->answers.accessibility;
    const setup_voice_option_t *option = &setup_voices[voice];
    int chosen = accessibility->voice == voice;
    char name[TEXT_CAPACITY];
    snprintf(name, sizeof(name), "%s, %s", option->name, option->description);
    toolkit_next(canvas, &(toolkit_next_t){ .name = name });
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ *row, TOOLKIT_REGION_FOCUSABLE | (chosen ? TOOLKIT_REGION_CHECKED : 0), NULL, VOICE_GROUP });
    if ((state & TOOLKIT_ACTIVATED) && !chosen) {
        accessibility->voice = voice;
        setup_accessibility_apply(page->wizard);
        voice_sample(page->wizard, voice);
    }
    toolkit_color_t fill = chosen ? TOOLKIT_COLOR_ACCENT_TINT : state & TOOLKIT_HOVERED ? TOOLKIT_COLOR_CARD_HOVER : 0;
    if (fill) toolkit_draw_box(canvas, &(toolkit_box_t){ *row, VOICE_ROW_RADIUS, fill, NULL, 0, 0 });
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, row, VOICE_ROW_RADIUS);
    float middle = row->y + row->height / 2, x = row->x + VOICE_ROW_PADDING_X;
    toolkit_draw_radio(canvas, &(toolkit_mark_t){ { x, middle - RADIO_SIZE / 2, RADIO_SIZE, RADIO_SIZE }, chosen, 0 });
    x += RADIO_SIZE + VOICE_ROW_ITEM_GAP;
    float line = toolkit_text_line_height(canvas, TITLE_SIZE);
    toolkit_draw_text(canvas, &(toolkit_text_t){ option->name, x, middle - line / 2, TITLE_SIZE, TOOLKIT_WEIGHT_MEDIUM, TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
    float play_x = row->x + row->width - VOICE_ROW_PADDING_X - PLAY_SIZE;
    toolkit_text_t description = { option->description, 0, middle - toolkit_text_line_height(canvas, DETAIL_SIZE) / 2, DETAIL_SIZE, TOOLKIT_WEIGHT_REGULAR,
                                   TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
    description.x = play_x - VOICE_ROW_ITEM_GAP - toolkit_text_width(canvas, &description);
    toolkit_draw_text(canvas, &description);
    snprintf(name, sizeof(name), "Play %s", option->name);
    toolkit_next(canvas, &(toolkit_next_t){ .name = name });
    if (toolkit_button(canvas, &(toolkit_button_t){ { play_x, middle - PLAY_SIZE / 2, PLAY_SIZE, PLAY_SIZE }, NULL, "ic_fluent_play_20_filled",
                                                    TOOLKIT_BUTTON_STANDARD, 0, PLAY_SIZE / 2, 0, 0 }))
        voice_sample(page->wizard, voice);
}

static float separator_draw(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area) {
    toolkit_draw_box(canvas, &(toolkit_box_t){ { area->x, area->y, area->width, 1 }, 0, TOOLKIT_COLOR_STROKE_SUBTLE, NULL, 0, 0 });
    return INLINE_ROW_PADDING_TOP;
}

/* .speed-row: "Speed", "Slower", the slider, "Faster" and the value. */
static void speed_row_draw(const page_t *page, const toolkit_rectangle_t *row) {
    toolkit_canvas_t *canvas = page->canvas;
    setup_accessibility_t *accessibility = &page->wizard->answers.accessibility;
    float line = toolkit_text_line_height(canvas, DETAIL_SIZE), text_y = row->y + (row->height - line) / 2;
    char value[TEXT_CAPACITY];
    snprintf(value, sizeof(value), "%.1f×", (double)accessibility->speed);
    toolkit_text_t label = { "Speed", row->x, text_y, DETAIL_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
    toolkit_text_t slower = label, faster = label, shown = { value, 0, row->y + (row->height - toolkit_text_line_height(canvas, TITLE_SIZE)) / 2, TITLE_SIZE,
                                                              TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    slower.text = "Slower";
    faster.text = "Faster";
    toolkit_draw_text(canvas, &label);
    float value_width = toolkit_text_width(canvas, &(toolkit_text_t){ "2.0×", 0, 0, TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, 0, 0 });
    float slower_width = toolkit_text_width(canvas, &slower), faster_width = toolkit_text_width(canvas, &faster);
    float free = row->width - slower_width - faster_width - value_width - 4 * HEADER_GAP;   /* "Speed" and the slider share it (flex: 1) */
    float label_width = toolkit_text_width(canvas, &label), slider_width = free / 2 < free - label_width ? free / 2 : free - label_width;
    slower.x = row->x + free - slider_width + HEADER_GAP;
    float slider_x = slower.x + slower_width + HEADER_GAP;
    faster.x = slider_x + slider_width + HEADER_GAP;
    shown.x = faster.x + faster_width + HEADER_GAP;
    toolkit_draw_text(canvas, &slower);
    toolkit_draw_text(canvas, &faster);
    toolkit_draw_text(canvas, &shown);
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Speed" });
    if (toolkit_slider(canvas, &(toolkit_slider_t){ { slider_x, row->y, slider_width, row->height }, &accessibility->speed, SPEED_MINIMUM, SPEED_MAXIMUM,
                                                    SPEED_STEP }))
        setup_accessibility_apply(page->wizard);
}

static void test_row_draw(const page_t *page, const toolkit_rectangle_t *row) {
    toolkit_canvas_t *canvas = page->canvas;
    const setup_accessibility_t *accessibility = &page->wizard->answers.accessibility;
    char quote[TEXT_CAPACITY];
    int hungarian = !strncmp(setup_languages[page->wizard->answers.language].locale, "hu", 2);
    snprintf(quote, sizeof(quote), hungarian ? "“Szia! Ez %s hangja.”" : "“Hello! This is the voice of %s.”", setup_voices[accessibility->voice].name);
    toolkit_text_t text = { quote, row->x, 0, TITLE_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, row->width - TEST_BUTTON_WIDTH - HEADER_GAP };
    text.y = row->y + (row->height - toolkit_text_height(canvas, &text)) / 2;
    toolkit_draw_text(canvas, &text);
    if (toolkit_button(canvas, &(toolkit_button_t){ { row->x + row->width - TEST_BUTTON_WIDTH, row->y + (row->height - TEST_BUTTON_HEIGHT) / 2, TEST_BUTTON_WIDTH,
                                                      TEST_BUTTON_HEIGHT }, "Test voice", "ic_fluent_play_20_filled", TOOLKIT_BUTTON_ACCENT, 0, 0, 0, 1 }))
        voice_sample(page->wizard, accessibility->voice);
}

/* The .voice-card: header, the voices of the language, speed and the test line; returns its height. */
static float voice_card_draw(const page_t *page, const toolkit_rectangle_t *column, float height) {
    toolkit_canvas_t *canvas = page->canvas;
    toolkit_draw_box(canvas, &(toolkit_box_t){ { column->x, column->y, column->width, height }, VOICE_RADIUS, TOOLKIT_COLOR_CARD, NULL, VOICE_STROKE, 1 });
    toolkit_rectangle_t inner = { column->x + VOICE_PADDING_X, column->y + VOICE_PADDING_Y, column->width - 2 * VOICE_PADDING_X, 0 };
    float y = inner.y + voice_header_draw(page, &inner) + VOICE_GAP;
    char group[TEXT_CAPACITY];
    snprintf(group, sizeof(group), "Voice · %s", setup_languages[page->wizard->answers.language].native_name);
    y += toolkit_draw_text(canvas, &(toolkit_text_t){ group, inner.x, y, DETAIL_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_SECONDARY, inner.width }) + VOICE_GAP;
    for (int voice = 0; voice < SETUP_VOICE_COUNT; voice++, y += VOICE_ROW_HEIGHT + VOICE_ROW_GAP)
        voice_row_draw(page, (setup_voice_t)voice, &(toolkit_rectangle_t){ inner.x, y, inner.width, VOICE_ROW_HEIGHT });
    y += VOICE_GAP - VOICE_ROW_GAP;
    y += separator_draw(canvas, &(toolkit_rectangle_t){ inner.x, y, inner.width, 0 });
    speed_row_draw(page, &(toolkit_rectangle_t){ inner.x, y, inner.width, INLINE_ROW_HEIGHT });
    y += INLINE_ROW_HEIGHT + VOICE_GAP;
    y += separator_draw(canvas, &(toolkit_rectangle_t){ inner.x, y, inner.width, 0 });
    test_row_draw(page, &(toolkit_rectangle_t){ inner.x, y, inner.width, INLINE_ROW_HEIGHT });
    return y + INLINE_ROW_HEIGHT + VOICE_PADDING_Y - column->y;
}

static float setting_card_draw(const page_t *page, const setting_t *setting, const toolkit_rectangle_t *area) {
    float height = setup_card_height(page->canvas, &setting->card, area->width);
    toolkit_rectangle_t control = setup_card_draw(page->canvas, &setting->card, &(toolkit_rectangle_t){ area->x, area->y, area->width, height }, setting->position);
    toolkit_next(page->canvas, &(toolkit_next_t){ .name = setting->card.title });
    if (toolkit_toggle(page->canvas, &(toolkit_toggle_t){ control, setting->on, 0 })) setup_accessibility_apply(page->wizard);
    return height;
}

/* Returns the bottom of the column. */
static float voice_column_draw(const page_t *page, const toolkit_rectangle_t *column) {
    static float card_height;   /* the voice card's height from the last frame: its box is drawn before its content */
    float height = voice_card_draw(page, column, card_height);
    if (height != card_height) toolkit_redraw_after(page->canvas, 0);
    card_height = height;
    setup_accessibility_t *accessibility = &page->wizard->answers.accessibility;
    const setting_t settings[] = {
        { { "ic_fluent_dark_theme_24_regular", "High-contrast theme", "Strong colours, thick outlines", SETUP_CARD_SETTING, TOGGLE_WIDTH, 0 },
          &accessibility->high_contrast, SETUP_CARD_FIRST },
        { { "ic_fluent_slide_transition_24_regular", "Reduce motion", "No window animations or fades", SETUP_CARD_SETTING, TOGGLE_WIDTH, 0 },
          &accessibility->reduce_motion, SETUP_CARD_LAST },
    };
    toolkit_rectangle_t area = { column->x, column->y + height + SETTINGS_TOP, column->width, 0 };
    for (int index = 0; index < (int)(sizeof(settings) / sizeof(settings[0])); index++)
        area.y += setting_card_draw(page, &settings[index], &area) + SETUP_CARD_GROUP_GAP;
    return area.y - SETUP_CARD_GROUP_GAP;
}

static void accessibility_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout) {
    static setup_scroll_t scroll;
    const toolkit_rectangle_t *body = &layout->body;
    page_t page = { canvas, wizard };
    float width = (body->width - COLUMN_GAP) / 2, top = setup_scroll_begin(canvas, &scroll, body);
    float left = size_column_draw(&page, &(toolkit_rectangle_t){ body->x, top, width, 0 });
    float right = voice_column_draw(&page, &(toolkit_rectangle_t){ body->x + width + COLUMN_GAP, top, width, 0 });
    setup_scroll_end(canvas, &scroll, body, left > right ? left : right);
}

const setup_page_t setup_page_accessibility = {
    .title = "Make it easy to see and hear",
    .lead = "Choose how big text and icons are, and whether OcarinaOs reads the screen aloud.",
    .draw = accessibility_draw,
};
