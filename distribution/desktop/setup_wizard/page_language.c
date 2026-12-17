/* distribution/desktop/setup_wizard/page_language.c — page 1: welcome and language (docs/design/setup-welcome-mockup.png). */
#include "setup_wizard.h"
#include <string.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define LANGUAGE_LIMIT        32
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
#define MARKER_WIDTH          3.0f
#define MARKER_HEIGHT         18.0f
#define MARKER_RADIUS         1.5f
#define LOGO_SIZE             148.0f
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
    { "Magyar", "Hungarian", "hu_HU" },             { "English (United States)", "English", "en_US" },
    { "English (United Kingdom)", "English", "en_GB" }, { "Deutsch", "German", "de_DE" },
    { "Français", "French", "fr_FR" },              { "Español", "Spanish", "es_ES" },
    { "Polski", "Polish", "pl_PL" },                { "Română", "Romanian", "ro_RO" },
    { "Slovenčina", "Slovak", "sk_SK" },            { "Čeština", "Czech", "cs_CZ" },
    { "Hrvatski", "Croatian", "hr_HR" },            { "Slovenščina", "Slovenian", "sl_SI" },
    { "Srpski", "Serbian", "sr_RS" },               { "Italiano", "Italian", "it_IT" },
    { "Nederlands", "Dutch", "nl_NL" },             { "Português (Brasil)", "Portuguese", "pt_BR" },
    { "Português (Portugal)", "Portuguese", "pt_PT" }, { "Dansk", "Danish", "da_DK" },
    { "Norsk bokmål", "Norwegian", "nb_NO" },       { "Svenska", "Swedish", "sv_SE" },
    { "Suomi", "Finnish", "fi_FI" },                { "Türkçe", "Turkish", "tr_TR" },
    { "Ελληνικά", "Greek", "el_GR" },               { "Български", "Bulgarian", "bg_BG" },
    { "Українська", "Ukrainian", "uk_UA" },         { "Русский", "Russian", "ru_RU" },
};
const int setup_language_count = sizeof(setup_languages) / sizeof(setup_languages[0]);

static const toolkit_gradient_stop_t card_stops[] = { { 0, 0x334CC2FF }, { 1, 0x298C52FF } };
static const char *const greetings[] = { "Üdvözöljük!", "Welcome!", "Willkommen!", "Bienvenue!" };

/* Languages whose native or English name contains the search text; at most LANGUAGE_LIMIT, so a scan is fine. */
static int language_filter(const setup_wizard_t *wizard, int matches[LANGUAGE_LIMIT]) {
    int count = 0;
    for (int index = 0; index < setup_language_count && count < LANGUAGE_LIMIT; index++) {
        const setup_language_t *language = &setup_languages[index];
        if (!wizard->language_search[0] || strcasestr(language->native_name, wizard->language_search) ||
            strcasestr(language->english_name, wizard->language_search))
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

typedef struct {
    toolkit_rectangle_t area;       /* the whole row, partly scrolled out of view */
    toolkit_rectangle_t visible;    /* the part inside the list, the only part that takes clicks */
    int                 language;
} row_t;

static void row_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const row_t *placed) {
    const toolkit_rectangle_t *row = &placed->area, *visible = &placed->visible;
    int index = placed->language;
    float top = row->y > visible->y ? row->y : visible->y, bottom = row->y + row->height < visible->y + visible->height ? row->y + row->height : visible->y + visible->height;
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ { row->x, top, row->width, bottom - top }, TOOLKIT_REGION_FOCUSABLE, NULL });
    if (state & TOOLKIT_ACTIVATED) wizard->language = index;
    int selected = wizard->language == index;
    toolkit_color_t fill = selected ? TOOLKIT_COLOR_ACCENT_TINT : (state & TOOLKIT_HOVERED) ? TOOLKIT_COLOR_CARD_HOVER : 0;
    toolkit_draw_box(canvas, &(toolkit_box_t){ *row, ROW_RADIUS, fill, NULL, 0, 0 });
    float middle = row->y + row->height / 2;
    if (selected)
        toolkit_draw_box(canvas, &(toolkit_box_t){ { row->x, middle - MARKER_HEIGHT / 2, MARKER_WIDTH, MARKER_HEIGHT }, MARKER_RADIUS, TOOLKIT_COLOR_ACCENT, NULL, 0, 0 });
    float x = row->x + ROW_PADDING;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_local_language_24_regular", { x, middle - ROW_ICON_SIZE / 2, ROW_ICON_SIZE, ROW_ICON_SIZE },
                                                 TOOLKIT_COLOR_TEXT_PRIMARY });
    toolkit_draw_text(canvas, &(toolkit_text_t){ setup_languages[index].native_name, x + ROW_ICON_SIZE + ROW_PADDING,
                                                 middle - toolkit_text_line_height(canvas, ROW_NAME_SIZE) / 2, ROW_NAME_SIZE, TOOLKIT_WEIGHT_MEDIUM,
                                                 TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
    row_end(canvas, &setup_languages[index], row, selected);
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, row, ROW_RADIUS);
}

static void scroll_settle(setup_wizard_t *wizard, const int *matches, int count, float visible_height) {
    float maximum = count * (ROW_HEIGHT + ROW_GAP) - ROW_GAP - visible_height;
    for (int position = 0; wizard->language_reveal && position < count; position++) {
        if (matches[position] != wizard->language) continue;
        float top = position * (ROW_HEIGHT + ROW_GAP);
        if (top < wizard->language_scroll) wizard->language_scroll = top;
        if (top + ROW_HEIGHT > wizard->language_scroll + visible_height) wizard->language_scroll = top + ROW_HEIGHT - visible_height;
    }
    wizard->language_reveal = 0;
    if (wizard->language_scroll > maximum) wizard->language_scroll = maximum;
    if (wizard->language_scroll < 0) wizard->language_scroll = 0;
}

static void rows_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const toolkit_rectangle_t *rows) {
    int matches[LANGUAGE_LIMIT], count = language_filter(wizard, matches);
    toolkit_region(canvas, &(toolkit_region_t){ *rows, 0, &wizard->language_scroll });
    scroll_settle(wizard, matches, count, rows->height);
    toolkit_canvas_clip(canvas, rows);
    for (int position = 0; position < count; position++) {
        toolkit_rectangle_t row = { rows->x, rows->y + position * (ROW_HEIGHT + ROW_GAP) - wizard->language_scroll, rows->width, ROW_HEIGHT };
        if (row.y + row.height > rows->y && row.y < rows->y + rows->height) row_draw(canvas, wizard, &(row_t){ row, *rows, matches[position] });
    }
    toolkit_canvas_clip(canvas, NULL);
}

static void list_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const toolkit_rectangle_t *list) {
    toolkit_draw_box(canvas, &(toolkit_box_t){ *list, LIST_RADIUS, TOOLKIT_COLOR_CARD, NULL, LIST_STROKE, 1 });
    toolkit_text_field_t search = {
        { list->x + LIST_PADDING + SEARCH_MARGIN, list->y + LIST_PADDING + SEARCH_MARGIN, list->width - 2 * (LIST_PADDING + SEARCH_MARGIN), SEARCH_HEIGHT },
        wizard->language_search, SETUP_SEARCH_CAPACITY, "Search languages", "ic_fluent_search_20_regular", SEARCH_TEXT_SIZE,
    };
    if (toolkit_text_field(canvas, &search)) wizard->language_scroll = 0;
    float rows_top = search.area.y + SEARCH_HEIGHT + SEARCH_MARGIN_BOTTOM;
    rows_draw(canvas, wizard, &(toolkit_rectangle_t){ list->x + LIST_PADDING, rows_top, list->width - 2 * LIST_PADDING, list->y + list->height - LIST_PADDING - rows_top });
}

static float greetings_draw(toolkit_canvas_t *canvas, float x, float y) {
    for (size_t index = 0; index < sizeof(greetings) / sizeof(greetings[0]); index++) {
        toolkit_text_t text = { greetings[index], x, y, GREETING_SIZE, index == 0 ? TOOLKIT_WEIGHT_SEMIBOLD : TOOLKIT_WEIGHT_REGULAR,
                                index == 0 ? TOOLKIT_COLOR_ACCENT : TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
        toolkit_draw_text(canvas, &text);
        x += toolkit_text_width(canvas, &text) + GREETING_GAP;
    }
    return toolkit_text_line_height(canvas, GREETING_SIZE);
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

static void logo_draw(toolkit_canvas_t *canvas, const setup_wizard_t *wizard, float x, float y) {
    toolkit_gradient_stop_t glow_stops[] = { { 0, LOGO_GLOW }, { 1, LOGO_GLOW & 0x00FFFFFFu } };
    float glow_size = LOGO_SIZE + 2 * LOGO_GLOW_SPREAD;
    toolkit_gradient_t glow = { { x - LOGO_GLOW_SPREAD, y + LOGO_GLOW_DROP - LOGO_GLOW_SPREAD, glow_size, glow_size }, 1, 0.5f, 0.5f, 0, 0, 0.5f, 0.5f, glow_stops, 2 };
    toolkit_draw_gradient(canvas, &glow);
    toolkit_draw_image(canvas, wizard->logo, &(toolkit_rectangle_t){ x, y, LOGO_SIZE, LOGO_SIZE });
}

static void hero_draw(toolkit_canvas_t *canvas, const setup_wizard_t *wizard, const toolkit_rectangle_t *hero) {
    toolkit_text_t lead = { "Let's set up your computer. First, choose the language you want to use. You can change it later in Settings.",
                            hero->x, 0, LEAD_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, hero->width < LEAD_WIDTH ? hero->width : LEAD_WIDTH };
    float card_width = hero->width < CARD_WIDTH ? hero->width : CARD_WIDTH, card = card_height(canvas, card_width);
    float title_height = toolkit_text_line_height(canvas, TITLE_SIZE);
    float total = LOGO_SIZE + LOGO_BOTTOM + title_height + GREETING_TOP + toolkit_text_line_height(canvas, GREETING_SIZE) + GREETING_BOTTOM +
                  toolkit_text_height(canvas, &lead) + CARD_TOP + card;
    float y = hero->y + (hero->height - total) / 2;
    logo_draw(canvas, wizard, hero->x, y);
    y += LOGO_SIZE + LOGO_BOTTOM;
    toolkit_draw_text(canvas, &(toolkit_text_t){ "Welcome to OcarinaOs", hero->x, y, TITLE_SIZE, TOOLKIT_WEIGHT_BOLD, TOOLKIT_COLOR_TEXT_PRIMARY, hero->width });
    y += title_height + GREETING_TOP;
    y += greetings_draw(canvas, hero->x, y) + GREETING_BOTTOM;
    lead.y = y;
    y += toolkit_draw_text(canvas, &lead) + CARD_TOP;
    card_draw(canvas, &(toolkit_rectangle_t){ hero->x, y, card_width, card });
}

void setup_language_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout) {
    const toolkit_rectangle_t *body = &layout->body;
    float list_width = body->width * LIST_WIDTH_SHARE < LIST_WIDTH ? body->width * LIST_WIDTH_SHARE : LIST_WIDTH;
    float chrome = SEARCH_HEIGHT + 2 * (LIST_PADDING + SEARCH_MARGIN) + SEARCH_MARGIN_BOTTOM - SEARCH_MARGIN;
    int rows = (int)((body->height - chrome + ROW_GAP) / (ROW_HEIGHT + ROW_GAP));
    if (rows > VISIBLE_ROWS) rows = VISIBLE_ROWS;
    if (rows < 1) rows = 1;
    float list_height = chrome + rows * (ROW_HEIGHT + ROW_GAP) - ROW_GAP;
    hero_draw(canvas, wizard, &(toolkit_rectangle_t){ body->x, body->y, body->width - list_width - COLUMN_GAP, body->height });
    list_draw(canvas, wizard, &(toolkit_rectangle_t){ body->x + body->width - list_width, body->y + (body->height - list_height) / 2, list_width, list_height });
    if (setup_footer_draw(canvas, layout, "Time, date and keyboard follow the language; the next pages let you change them."))
        wizard->step = SETUP_STEP_TEXT_SIZE;
}

/* Up and Down move the selection through the filtered list; Enter goes on when no button has the focus. */
int setup_language_key(setup_wizard_t *wizard, const toolkit_key_t *key) {
    if (key->keysym == XKB_KEY_Return || key->keysym == XKB_KEY_KP_Enter) { wizard->step = SETUP_STEP_TEXT_SIZE; return 1; }
    if (key->keysym != XKB_KEY_Up && key->keysym != XKB_KEY_Down) return 0;
    int matches[LANGUAGE_LIMIT], count = language_filter(wizard, matches), position = -1;
    if (count == 0) return 1;
    for (int index = 0; index < count; index++) if (matches[index] == wizard->language) position = index;
    if (position < 0) position = key->keysym == XKB_KEY_Down ? 0 : count - 1;
    else position += key->keysym == XKB_KEY_Down ? (position < count - 1) : -(position > 0);
    wizard->language = matches[position];
    wizard->language_reveal = 1;
    return 1;
}
