/* distribution/desktop/setup_wizard/page_language.c — page 1: welcome and language (docs/design/setup-welcome-mockup.png). */
#include "setup_wizard.h"
#include <string.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define LANGUAGE_LIMIT        32
#define SEARCH_CAPACITY       64
#define VISIBLE_ROWS          9         /* as in the mockup; the rest scroll */
#define LIST_WIDTH            520.0f
#define LIST_WIDTH_SHARE      0.45f
#define COLUMN_GAP            48.0f
#define LIST_RADIUS           8.0f
#define LIST_STROKE           0x0DFFFFFFu
#define LIST_PADDING          6.0f
#define SEARCH_MARGIN         4.0f
#define SEARCH_MARGIN_BOTTOM  8.0f
#define SEARCH_HEIGHT         40.0f
#define SEARCH_TEXT_SIZE      15.0f
#define ROW_HEIGHT            50.0f
#define ROW_GAP               2.0f
#define ROW_RADIUS            6.0f
#define ROW_PADDING           14.0f
#define ROW_ICON_SIZE         22.0f
#define ROW_NAME_SIZE         16.0f
#define ROW_DETAIL_SIZE       12.8f
#define ROW_CHECK_SIZE        20.0f
#define ROW_END_GAP           12.0f
#define LOGO_SIZE             148.0f
#define LOGO_MINIMUM_SIZE     72.0f     /* smaller than this and the logo is left out */
#define LOGO_GLOW             0x594C78FFu   /* box-shadow rgba(76, 120, 255, 0.35) */
#define LOGO_GLOW_SPREAD      48.0f
#define LOGO_GLOW_DROP        18.0f
#define LOGO_BOTTOM           28.0f
#define TITLE_SIZE            46.0f
#define GREETING_SIZE         17.0f
#define GREETING_TOP          14.0f
#define GREETING_BOTTOM       18.0f
#define GREETING_GAP          18.0f
#define LEAD_SIZE             16.0f
#define LEAD_WIDTH            520.0f
#define CARD_TOP              30.0f
#define CARD_WIDTH            560.0f
#define CARD_PADDING_X        20.0f
#define CARD_PADDING_Y        18.0f
#define CARD_RADIUS           12.0f
#define CARD_STROKE           0x734CC2FFu   /* rgba(76, 194, 255, 0.45) */
#define CARD_ANGLE            135.0f
#define CARD_ICON_SIZE        60.0f
#define CARD_ICON_RING        8.0f
#define CARD_ICON_RING_COLOR  0x294CC2FFu
#define CARD_GLYPH_SIZE       30.0f
#define CARD_GAP              18.0f
#define CARD_TITLE_SIZE       18.0f
#define CARD_TEXT_SIZE        14.0f
#define CARD_TEXT_TOP         4.0f

const setup_language_t setup_languages[] = {
    { "Magyar", "Hungarian", "hu_HU", "hu", "Europe/Budapest" },
    { "English (United States)", "English", "en_US", "us", "America/New_York" },
    { "English (United Kingdom)", "English", "en_GB", "gb", "Europe/London" },
    { "Deutsch", "German", "de_DE", "de", "Europe/Berlin" },
    { "Français", "French", "fr_FR", "fr", "Europe/Paris" },
    { "Español", "Spanish", "es_ES", "es", "Europe/Madrid" },
    { "Polski", "Polish", "pl_PL", "pl", "Europe/Warsaw" },
    { "Română", "Romanian", "ro_RO", "ro", "Europe/Bucharest" },
    { "Slovenčina", "Slovak", "sk_SK", "sk", "Europe/Bratislava" },
    { "Čeština", "Czech", "cs_CZ", "cz", "Europe/Prague" },
    { "Hrvatski", "Croatian", "hr_HR", "hr", "Europe/Zagreb" },
    { "Slovenščina", "Slovenian", "sl_SI", "si", "Europe/Ljubljana" },
    { "Srpski", "Serbian", "sr_RS", "rs", "Europe/Belgrade" },
    { "Italiano", "Italian", "it_IT", "it", "Europe/Rome" },
    { "Nederlands", "Dutch", "nl_NL", "nl", "Europe/Amsterdam" },
    { "Português (Brasil)", "Portuguese", "pt_BR", "br", "America/Sao_Paulo" },
    { "Português (Portugal)", "Portuguese", "pt_PT", "pt", "Europe/Lisbon" },
    { "Dansk", "Danish", "da_DK", "dk", "Europe/Copenhagen" },
    { "Norsk bokmål", "Norwegian", "nb_NO", "no", "Europe/Oslo" },
    { "Svenska", "Swedish", "sv_SE", "se", "Europe/Stockholm" },
    { "Suomi", "Finnish", "fi_FI", "fi", "Europe/Helsinki" },
    { "Türkçe", "Turkish", "tr_TR", "tr", "Europe/Istanbul" },
    { "Ελληνικά", "Greek", "el_GR", "gr", "Europe/Athens" },
    { "Български", "Bulgarian", "bg_BG", "bg", "Europe/Sofia" },
    { "Українська", "Ukrainian", "uk_UA", "ua", "Europe/Kyiv" },
    { "Русский", "Russian", "ru_RU", "ru", "Europe/Moscow" },
};
const int setup_language_count = sizeof(setup_languages) / sizeof(setup_languages[0]);

/* The list's own state; the chosen language itself is an answer. */
static struct {
    char  search[SEARCH_CAPACITY];
    float scroll;
    int   reveal;                 /* scroll the chosen row into view on the next frame */
    int   language_on_entry;      /* a different language on leaving brings its keyboard layout and time zone */
} view;

static const toolkit_gradient_stop_t card_stops[] = { { 0, 0x334CC2FF }, { 1, 0x298C52FF } };
static const char *const greetings[] = { "Üdvözöljük!", "Welcome!", "Willkommen!", "Bienvenue!" };

/* Languages whose native or English name contains the search text; at most LANGUAGE_LIMIT, so a scan is fine. */
static int language_filter(int matches[LANGUAGE_LIMIT]) {
    int count = 0;
    for (int index = 0; index < setup_language_count && count < LANGUAGE_LIMIT; index++) {
        const setup_language_t *language = &setup_languages[index];
        if (!view.search[0] || strcasestr(language->native_name, view.search) || strcasestr(language->english_name, view.search))
            matches[count++] = index;
    }
    return count;
}

static void row_end(toolkit_canvas_t *canvas, const setup_language_t *language, const toolkit_rectangle_t *row, int selected) {
    float right = row->x + row->width - ROW_PADDING, middle = row->y + row->height / 2;
    if (selected) {
        right -= ROW_CHECK_SIZE;
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_checkmark_20_regular", { right, middle - ROW_CHECK_SIZE / 2, ROW_CHECK_SIZE, ROW_CHECK_SIZE },
                                                     TOOLKIT_COLOR_ACCENT });
        right -= ROW_END_GAP;
    }
    toolkit_text_t detail = { language->english_name, 0, middle - toolkit_text_line_height(canvas, ROW_DETAIL_SIZE) / 2, ROW_DETAIL_SIZE,
                              TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
    detail.x = right - toolkit_text_width(canvas, &detail);
    toolkit_draw_text(canvas, &detail);
}

static void row_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const toolkit_rectangle_t *row, int index) {
    int selected = wizard->answers.language == index;
    uint32_t state = toolkit_card(canvas, &(toolkit_card_t){ *row, TOOLKIT_CARD_ROW, selected, 0, ROW_RADIUS, 0 });
    if (state & TOOLKIT_ACTIVATED) wizard->answers.language = index;
    float middle = row->y + row->height / 2, x = row->x + ROW_PADDING;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_local_language_24_regular", { x, middle - ROW_ICON_SIZE / 2, ROW_ICON_SIZE, ROW_ICON_SIZE },
                                                 TOOLKIT_COLOR_TEXT_PRIMARY });
    toolkit_draw_text(canvas, &(toolkit_text_t){ setup_languages[index].native_name, x + ROW_ICON_SIZE + ROW_PADDING,
                                                 middle - toolkit_text_line_height(canvas, ROW_NAME_SIZE) / 2, ROW_NAME_SIZE, TOOLKIT_WEIGHT_MEDIUM,
                                                 TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
    row_end(canvas, &setup_languages[index], row, wizard->answers.language == index);
}

static void scroll_settle(const setup_wizard_t *wizard, const int *matches, int count, float visible_height) {
    float maximum = count * (ROW_HEIGHT + ROW_GAP) - ROW_GAP - visible_height;
    for (int position = 0; view.reveal && position < count; position++) {
        if (matches[position] != wizard->answers.language) continue;
        float top = position * (ROW_HEIGHT + ROW_GAP);
        if (top < view.scroll) view.scroll = top;
        if (top + ROW_HEIGHT > view.scroll + visible_height) view.scroll = top + ROW_HEIGHT - visible_height;
    }
    view.reveal = 0;
    if (view.scroll > maximum) view.scroll = maximum;
    if (view.scroll < 0) view.scroll = 0;
}

static void rows_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const toolkit_rectangle_t *rows) {
    int matches[LANGUAGE_LIMIT], count = language_filter(matches);
    toolkit_region(canvas, &(toolkit_region_t){ *rows, 0, &view.scroll, 0 });
    scroll_settle(wizard, matches, count, rows->height);
    toolkit_canvas_clip(canvas, rows);
    for (int position = 0; position < count; position++) {
        toolkit_rectangle_t row = { rows->x, rows->y + position * (ROW_HEIGHT + ROW_GAP) - view.scroll, rows->width, ROW_HEIGHT };
        if (row.y + row.height > rows->y && row.y < rows->y + rows->height) row_draw(canvas, wizard, &row, matches[position]);
    }
    toolkit_canvas_clip(canvas, NULL);
}

static void list_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const toolkit_rectangle_t *list) {
    toolkit_draw_box(canvas, &(toolkit_box_t){ *list, LIST_RADIUS, TOOLKIT_COLOR_CARD, NULL, LIST_STROKE, 1 });
    toolkit_text_field_t search = {
        { list->x + LIST_PADDING + SEARCH_MARGIN, list->y + LIST_PADDING + SEARCH_MARGIN, list->width - 2 * (LIST_PADDING + SEARCH_MARGIN), SEARCH_HEIGHT },
        view.search, SEARCH_CAPACITY, "Search languages", "ic_fluent_search_20_regular", SEARCH_TEXT_SIZE,
    };
    if (toolkit_text_field(canvas, &search)) view.scroll = 0;
    float rows_top = search.area.y + SEARCH_HEIGHT + SEARCH_MARGIN_BOTTOM;
    rows_draw(canvas, wizard, &(toolkit_rectangle_t){ list->x + LIST_PADDING, rows_top, list->width - 2 * LIST_PADDING, list->y + list->height - LIST_PADDING - rows_top });
}

/* The greetings in a row that wraps at the area's width; returns the height of their rows. */
static float greetings_flow(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area, int draw) {
    float line = toolkit_text_line_height(canvas, GREETING_SIZE), x = area->x, y = area->y;
    for (size_t index = 0; index < sizeof(greetings) / sizeof(greetings[0]); index++) {
        toolkit_text_t text = { greetings[index], 0, 0, GREETING_SIZE, index == 0 ? TOOLKIT_WEIGHT_SEMIBOLD : TOOLKIT_WEIGHT_REGULAR,
                                index == 0 ? TOOLKIT_COLOR_ACCENT : TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
        float width = toolkit_text_width(canvas, &text);
        if (x > area->x && x + width > area->x + area->width) { x = area->x; y += line; }
        text.x = x;
        text.y = y;
        if (draw) toolkit_draw_text(canvas, &text);
        x += width + GREETING_GAP;
    }
    return y + line - area->y;
}

static toolkit_text_t card_text(float x, float y, float width) {
    return (toolkit_text_t){ "Press [Space] now, or [Ctrl]+[Alt]+[R] on any page. Setup can be finished with the keyboard alone.",
                             x, y, CARD_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, width };
}

static float card_height(toolkit_canvas_t *canvas, float width) {
    toolkit_text_t text = card_text(0, 0, width - 2 * CARD_PADDING_X - CARD_ICON_SIZE - CARD_GAP);
    float content = toolkit_text_line_height(canvas, CARD_TITLE_SIZE) + CARD_TEXT_TOP + toolkit_text_with_keys_height(canvas, &text);
    return 2 * CARD_PADDING_Y + (content > CARD_ICON_SIZE ? content : CARD_ICON_SIZE);
}

static void card_draw(toolkit_canvas_t *canvas, const toolkit_rectangle_t *card) {
    toolkit_gradient_t fill = { .area = *card, .stops = card_stops, .stop_count = sizeof(card_stops) / sizeof(card_stops[0]) };
    toolkit_gradient_set_angle(&fill, CARD_ANGLE);
    toolkit_draw_box(canvas, &(toolkit_box_t){ *card, CARD_RADIUS, 0, &fill, CARD_STROKE, 1 });
    float icon_x = card->x + CARD_PADDING_X, middle = card->y + card->height / 2;
    toolkit_draw_box(canvas, &(toolkit_box_t){ { icon_x - CARD_ICON_RING, middle - CARD_ICON_SIZE / 2 - CARD_ICON_RING, CARD_ICON_SIZE + 2 * CARD_ICON_RING,
                                                 CARD_ICON_SIZE + 2 * CARD_ICON_RING }, CARD_ICON_SIZE / 2 + CARD_ICON_RING, CARD_ICON_RING_COLOR, NULL, 0, 0 });
    toolkit_draw_box(canvas, &(toolkit_box_t){ { icon_x, middle - CARD_ICON_SIZE / 2, CARD_ICON_SIZE, CARD_ICON_SIZE }, CARD_ICON_SIZE / 2, TOOLKIT_COLOR_ACCENT, NULL, 0, 0 });
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_read_aloud_24_regular", { icon_x + (CARD_ICON_SIZE - CARD_GLYPH_SIZE) / 2, middle - CARD_GLYPH_SIZE / 2,
                                                 CARD_GLYPH_SIZE, CARD_GLYPH_SIZE }, TOOLKIT_COLOR_TEXT_ON_ACCENT });
    float text_x = icon_x + CARD_ICON_SIZE + CARD_GAP, text_width = card->x + card->width - CARD_PADDING_X - text_x;
    float title_height = toolkit_text_line_height(canvas, CARD_TITLE_SIZE);
    toolkit_text_t keys = card_text(text_x, 0, text_width);
    float top = middle - (title_height + CARD_TEXT_TOP + toolkit_text_with_keys_height(canvas, &keys)) / 2;
    toolkit_draw_text(canvas, &(toolkit_text_t){ "Read this page aloud", text_x, top, CARD_TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
    keys.y = top + title_height + CARD_TEXT_TOP;
    toolkit_draw_text_with_keys(canvas, &keys);
}

static void logo_draw(toolkit_canvas_t *canvas, const setup_wizard_t *wizard, const toolkit_rectangle_t *logo) {
    toolkit_gradient_stop_t glow_stops[] = { { 0, LOGO_GLOW }, { 1, LOGO_GLOW & 0x00FFFFFFu } };
    float scale = logo->width / LOGO_SIZE, spread = LOGO_GLOW_SPREAD * scale, glow_size = logo->width + 2 * spread;
    toolkit_gradient_t glow = { { logo->x - spread, logo->y + LOGO_GLOW_DROP * scale - spread, glow_size, glow_size }, 1, 0.5f, 0.5f, 0, 0, 0.5f, 0.5f, glow_stops, 2 };
    toolkit_draw_gradient(canvas, &glow);
    toolkit_draw_image(canvas, wizard->logo, logo);
}

typedef struct {
    toolkit_text_t title, lead;
    float          card_width, card_height, logo_size;
} hero_layout_t;

/* Measures every hero part at the hero's width; the logo shrinks, then goes, when the hero is short. Returns the total height. */
static float hero_measure(toolkit_canvas_t *canvas, const toolkit_rectangle_t *hero, hero_layout_t *layout) {
    layout->title = (toolkit_text_t){ "Welcome to OcarinaOs", hero->x, 0, TITLE_SIZE, TOOLKIT_WEIGHT_BOLD, TOOLKIT_COLOR_TEXT_PRIMARY, hero->width };
    layout->lead = (toolkit_text_t){ "Let's set up your computer. First, choose the language you want to use. You can change it later in Settings.",
                                     hero->x, 0, LEAD_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, hero->width < LEAD_WIDTH ? hero->width : LEAD_WIDTH };
    layout->card_width = hero->width < CARD_WIDTH ? hero->width : CARD_WIDTH;
    layout->card_height = card_height(canvas, layout->card_width);
    float text = toolkit_text_height(canvas, &layout->title) + GREETING_TOP + greetings_flow(canvas, &(toolkit_rectangle_t){ hero->x, 0, hero->width, 0 }, 0) +
                 GREETING_BOTTOM + toolkit_text_height(canvas, &layout->lead) + CARD_TOP + layout->card_height;
    float room = hero->height - text - LOGO_BOTTOM;
    layout->logo_size = room < LOGO_SIZE ? room : LOGO_SIZE;
    if (layout->logo_size < LOGO_MINIMUM_SIZE) layout->logo_size = 0;
    return text + (layout->logo_size > 0 ? layout->logo_size + LOGO_BOTTOM : 0);
}

static void hero_draw(toolkit_canvas_t *canvas, const setup_wizard_t *wizard, const toolkit_rectangle_t *hero) {
    hero_layout_t layout;
    float total = hero_measure(canvas, hero, &layout);
    float y = hero->y + (total < hero->height ? (hero->height - total) / 2 : 0);
    if (layout.logo_size > 0) {
        logo_draw(canvas, wizard, &(toolkit_rectangle_t){ hero->x, y, layout.logo_size, layout.logo_size });
        y += layout.logo_size + LOGO_BOTTOM;
    }
    layout.title.y = y;
    y += toolkit_draw_text(canvas, &layout.title) + GREETING_TOP;
    y += greetings_flow(canvas, &(toolkit_rectangle_t){ hero->x, y, hero->width, 0 }, 1) + GREETING_BOTTOM;
    layout.lead.y = y;
    y += toolkit_draw_text(canvas, &layout.lead) + CARD_TOP;
    card_draw(canvas, &(toolkit_rectangle_t){ hero->x, y, layout.card_width, layout.card_height });
}

static void language_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout) {
    const toolkit_rectangle_t *body = &layout->body;
    float list_width = body->width * LIST_WIDTH_SHARE < LIST_WIDTH ? body->width * LIST_WIDTH_SHARE : LIST_WIDTH;
    float chrome = SEARCH_HEIGHT + 2 * (LIST_PADDING + SEARCH_MARGIN) + SEARCH_MARGIN_BOTTOM - SEARCH_MARGIN;
    int rows = (int)((body->height - chrome + ROW_GAP) / (ROW_HEIGHT + ROW_GAP));
    if (rows > VISIBLE_ROWS) rows = VISIBLE_ROWS;
    if (rows < 1) rows = 1;
    float list_height = chrome + rows * (ROW_HEIGHT + ROW_GAP) - ROW_GAP;
    hero_draw(canvas, wizard, &(toolkit_rectangle_t){ body->x, body->y, body->width - list_width - COLUMN_GAP, body->height });
    list_draw(canvas, wizard, &(toolkit_rectangle_t){ body->x + body->width - list_width, body->y + (body->height - list_height) / 2, list_width, list_height });
    setup_footer_note(canvas, layout, "ic_fluent_globe_24_regular", "Time, date and keyboard follow the language; the next pages let you change them.");
}

/* Up and Down move the choice through the filtered list. */
static int language_key(setup_wizard_t *wizard, const toolkit_key_t *key) {
    if (key->keysym != XKB_KEY_Up && key->keysym != XKB_KEY_Down) return 0;
    int matches[LANGUAGE_LIMIT], count = language_filter(matches), position = -1;
    if (count == 0) return 1;
    for (int index = 0; index < count; index++) if (matches[index] == wizard->answers.language) position = index;
    if (position < 0) position = key->keysym == XKB_KEY_Down ? 0 : count - 1;
    else position += key->keysym == XKB_KEY_Down ? (position < count - 1) : -(position > 0);
    wizard->answers.language = matches[position];
    view.reveal = 1;
    return 1;
}

static void language_enter(setup_wizard_t *wizard) {
    view.language_on_entry = wizard->answers.language;
    view.reveal = 1;
}

static void language_leave(setup_wizard_t *wizard) {
    if (wizard->answers.language != view.language_on_entry) setup_answers_follow_language(&wizard->answers);
}

const setup_page_t setup_page_language = {
    .draw = language_draw, .key = language_key, .enter = language_enter, .leave = language_leave,
};
