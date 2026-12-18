/* distribution/desktop/setup_wizard/page_edition.c — page 7: personal or work use (docs/design/setup-edition-mockup.png). */
#include "setup_wizard.h"
#include <stddef.h>

#define OPTION_GROUP         1
#define OPTION_GAP           16.0f
#define OPTION_RADIUS        12.0f
#define OPTION_PADDING_X     22.0f
#define OPTION_PADDING_TOP   22.0f
#define OPTION_PADDING_BOTTOM 20.0f
#define OPTION_SPACING       10.0f
#define RADIO_SIZE           24.0f
#define RADIO_INSET          20.0f
#define ICON_SIZE            56.0f
#define TITLE_SIZE           21.0f
#define PILL_GAP             10.0f
#define TEXT_SIZE            14.0f
#define FEATURE_COUNT        4
#define FEATURES_TOP         4.0f
#define FEATURE_ICON_SIZE    18.0f
#define FEATURE_ICON_GAP     10.0f
#define FEATURE_GAP          8.0f
#define FOOTER_PADDING_TOP   12.0f
#define FOOTER_TEXT_SIZE     12.8f
#define FOOTER_ICON_SIZE     16.0f
#define FOOTER_ICON_GAP      8.0f
#define SHARED_TOP           16.0f
#define SHARED_PADDING_X     16.0f
#define SHARED_PADDING_Y     12.0f
#define SHARED_RADIUS        10.0f
#define SHARED_STROKE        0x0DFFFFFFu
#define SHARED_GAP           10.0f
#define CHIP_PADDING_X       12.0f
#define CHIP_PADDING_Y       6.0f
#define CHIP_RADIUS          16.0f
#define CHIP_FILL            0x0DFFFFFFu
#define CHIP_ICON_SIZE       18.0f
#define CHIP_ICON_GAP        8.0f
#define HINT_TOP             16.0f

typedef struct {
    const char *icon, *text;
} feature_t;

typedef struct {
    setup_edition_t    edition;
    const char        *icon, *title, *pill;
    setup_pill_style_t pill_style;
    const char        *text;
    feature_t          features[FEATURE_COUNT];
    feature_t          footer;
} option_t;

static const option_t options[] = {
    { SETUP_EDITION_PERSONAL, "ic_fluent_home_24_color", "For personal use", "Free · recommended", SETUP_PILL_ACCENT, "For you and your family at home.",
      { { "ic_fluent_checkmark_20_regular", "One administrator account: you" },
        { "ic_fluent_checkmark_20_regular", "Install any app or game from Store or the web" },
        { "ic_fluent_checkmark_20_regular", "Add family members later as standard users" },
        { "ic_fluent_checkmark_20_regular", "No roles, policies or licence key" } },
      { "ic_fluent_info_20_regular", "Free forever, with every feature for home use" } },
    { SETUP_EDITION_WORK, "ic_fluent_building_multiple_24_color", "For work or organisation", "Business edition", SETUP_PILL_BUSINESS,
      "For companies, schools and offices with an IT administrator.",
      { { "ic_fluent_people_24_regular", "Roles: administrators and standard users" },
        { "ic_fluent_shield_lock_24_regular", "Only administrators install apps" },
        { "ic_fluent_server_24_regular", "Join a directory (Active Directory, LDAP)" },
        { "ic_fluent_lock_closed_20_regular", "Disk encryption on by default" } },
      { "ic_fluent_key_24_regular", "Next step asks for your organisation's licence or directory server" } },
};

static const feature_t shared_features[] = {
    { "ic_fluent_games_20_regular", "Windows and Linux games" },
    { "ic_fluent_shield_checkmark_24_regular", "Malware protection" },
    { "ic_fluent_arrow_sync_20_regular", "Free updates" },
    { "ic_fluent_read_aloud_24_regular", "Read aloud" },
};

#define OPTION_COUNT ((int)(sizeof(options) / sizeof(options[0])))

typedef struct {
    toolkit_text_t text;              /* position, size, colour and wrap width; the feature brings the words */
    float          icon_size, icon_gap;
} feature_style_t;

static toolkit_text_t feature_text(const feature_t *feature, const feature_style_t *style) {
    toolkit_text_t text = style->text;
    text.text = feature->text;
    text.x += style->icon_size + style->icon_gap;
    if (text.maximum_width > 0) text.maximum_width -= style->icon_size + style->icon_gap;
    return text;
}

static float feature_height(toolkit_canvas_t *canvas, const feature_t *feature, const feature_style_t *style) {
    toolkit_text_t text = feature_text(feature, style);
    float height = toolkit_text_height(canvas, &text);
    return height > style->icon_size ? height : style->icon_size;
}

/* An icon in front of text that wraps at the style's width; returns the height they took. */
static float feature_draw(toolkit_canvas_t *canvas, const feature_t *feature, const feature_style_t *style) {
    float line = toolkit_text_line_height(canvas, style->text.size), icon = style->icon_size;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ feature->icon, { style->text.x, style->text.y + (line - icon) / 2, icon, icon }, style->text.color });
    toolkit_text_t text = feature_text(feature, style);
    float height = toolkit_draw_text(canvas, &text);
    return height > icon ? height : icon;
}

static feature_style_t feature_style(float x, float y, float width) {
    return (feature_style_t){ { NULL, x, y, TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, width }, FEATURE_ICON_SIZE, FEATURE_ICON_GAP };
}

static feature_style_t footer_style(float x, float y, float width) {
    return (feature_style_t){ { NULL, x, y, FOOTER_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, width }, FOOTER_ICON_SIZE, FOOTER_ICON_GAP };
}

static toolkit_text_t description(const option_t *option, float x, float width) {
    return (toolkit_text_t){ option->text, x, 0, TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, width };
}

/* The pill sits beside the title, or on a line of its own when both do not fit. */
static int pill_wraps(toolkit_canvas_t *canvas, const option_t *option, const toolkit_text_t *title) {
    return toolkit_text_width(canvas, title) + PILL_GAP + setup_pill_width(canvas, option->pill) > title->maximum_width;
}

static toolkit_text_t title_text(const option_t *option, float x, float width) {
    return (toolkit_text_t){ option->title, x, 0, TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, width };
}

static float title_height(toolkit_canvas_t *canvas, const option_t *option, float width) {
    toolkit_text_t title = title_text(option, 0, width);
    return toolkit_text_height(canvas, &title) + (pill_wraps(canvas, option, &title) ? PILL_GAP + setup_pill_height(canvas) : 0);
}

static float title_draw(toolkit_canvas_t *canvas, const option_t *option, const toolkit_rectangle_t *area) {
    toolkit_text_t title = title_text(option, area->x, area->width);
    title.y = area->y;
    float height = toolkit_draw_text(canvas, &title), line = toolkit_text_line_height(canvas, TITLE_SIZE);
    setup_pill_t pill = { option->pill, area->x + toolkit_text_width(canvas, &title) + PILL_GAP, area->y + (line - setup_pill_height(canvas)) / 2, option->pill_style };
    if (pill_wraps(canvas, option, &title)) {
        pill.x = area->x;
        pill.y = area->y + height + PILL_GAP;
        height += PILL_GAP + setup_pill_height(canvas);
    }
    setup_pill_draw(canvas, &pill);
    return height;
}

/* Height of the icon, title, description and features, without the footer. */
static float content_height(toolkit_canvas_t *canvas, const option_t *option, float width) {
    toolkit_text_t text = description(option, 0, width);
    float height = ICON_SIZE + OPTION_SPACING + title_height(canvas, option, width) + OPTION_SPACING + toolkit_text_height(canvas, &text) + OPTION_SPACING +
                   FEATURES_TOP + (FEATURE_COUNT - 1) * FEATURE_GAP;
    feature_style_t style = feature_style(0, 0, width);
    for (int index = 0; index < FEATURE_COUNT; index++) height += feature_height(canvas, &option->features[index], &style);
    return height;
}

static float footer_height(toolkit_canvas_t *canvas, const option_t *option, float width) {
    feature_style_t style = footer_style(0, 0, width);
    return OPTION_SPACING + FOOTER_PADDING_TOP + feature_height(canvas, &option->footer, &style);
}

static void content_draw(toolkit_canvas_t *canvas, const option_t *option, const toolkit_rectangle_t *card) {
    float x = card->x + OPTION_PADDING_X, width = card->width - 2 * OPTION_PADDING_X, y = card->y + OPTION_PADDING_TOP;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ option->icon, { x, y, ICON_SIZE, ICON_SIZE }, 0 });
    y += ICON_SIZE + OPTION_SPACING;
    y += title_draw(canvas, option, &(toolkit_rectangle_t){ x, y, width, 0 }) + OPTION_SPACING;
    toolkit_text_t text = description(option, x, width);
    text.y = y;
    y += toolkit_draw_text(canvas, &text) + OPTION_SPACING + FEATURES_TOP;
    for (int index = 0; index < FEATURE_COUNT; index++) {
        feature_style_t style = feature_style(x, y, width);
        y += feature_draw(canvas, &option->features[index], &style) + FEATURE_GAP;
    }
    float footer_top = card->y + card->height - OPTION_PADDING_BOTTOM - footer_height(canvas, option, width) + OPTION_SPACING;
    toolkit_draw_box(canvas, &(toolkit_box_t){ { x, footer_top, width, 1 }, 0, TOOLKIT_COLOR_STROKE_SUBTLE, NULL, 0, 0 });
    feature_style_t footer = footer_style(x, footer_top + FOOTER_PADDING_TOP, width);
    feature_draw(canvas, &option->footer, &footer);
}

static void option_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const option_t *option, const toolkit_rectangle_t *card) {
    int chosen = wizard->answers.edition == option->edition;
    uint32_t state = toolkit_card(canvas, &(toolkit_card_t){ *card, TOOLKIT_CARD_CHOICE, chosen, OPTION_GROUP, OPTION_RADIUS, 0 });
    if (state & TOOLKIT_ACTIVATED) wizard->answers.edition = option->edition;
    toolkit_rectangle_t radio = { card->x + card->width - RADIO_INSET - RADIO_SIZE, card->y + RADIO_INSET, RADIO_SIZE, RADIO_SIZE };
    toolkit_draw_radio(canvas, &(toolkit_mark_t){ radio, chosen, 0 });
    content_draw(canvas, option, card);
}

static float chip_width(toolkit_canvas_t *canvas, const feature_t *feature) {
    toolkit_text_t text = { feature->text, 0, 0, TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    return 2 * CHIP_PADDING_X + CHIP_ICON_SIZE + CHIP_ICON_GAP + toolkit_text_width(canvas, &text);
}

/* The chips in rows that wrap at the area's width; returns the rows' height. */
static float chips_flow(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area, int draw) {
    float chip = toolkit_text_line_height(canvas, TEXT_SIZE) + 2 * CHIP_PADDING_Y, x = area->x, y = area->y;
    for (size_t index = 0; index < sizeof(shared_features) / sizeof(shared_features[0]); index++) {
        float width = chip_width(canvas, &shared_features[index]);
        if (x > area->x && x + width > area->x + area->width) { x = area->x; y += chip + SHARED_GAP; }
        if (draw) {
            toolkit_draw_box(canvas, &(toolkit_box_t){ { x, y, width, chip }, CHIP_RADIUS, CHIP_FILL, NULL, 0, 0 });
            feature_style_t label = { { NULL, x + CHIP_PADDING_X, y + CHIP_PADDING_Y, TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, 0 },
                                      CHIP_ICON_SIZE, CHIP_ICON_GAP };
            feature_draw(canvas, &shared_features[index], &label);
        }
        x += width + SHARED_GAP;
    }
    return y + chip - area->y;
}

static float shared_draw(toolkit_canvas_t *canvas, float x, float y, float width) {
    toolkit_text_t title = { "Both include", x + SHARED_PADDING_X, 0, TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
    float chips_x = title.x + toolkit_text_width(canvas, &title) + SHARED_GAP;
    toolkit_rectangle_t chips = { chips_x, y + SHARED_PADDING_Y, x + width - SHARED_PADDING_X - chips_x, 0 };
    float height = chips_flow(canvas, &chips, 0) + 2 * SHARED_PADDING_Y;
    toolkit_draw_box(canvas, &(toolkit_box_t){ { x, y, width, height }, SHARED_RADIUS, TOOLKIT_COLOR_CARD, NULL, SHARED_STROKE, 1 });
    title.y = y + SHARED_PADDING_Y + CHIP_PADDING_Y;
    toolkit_draw_text(canvas, &title);
    chips_flow(canvas, &chips, 1);
    return height;
}

static void edition_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout) {
    const toolkit_rectangle_t *body = &layout->body;
    float width = (body->width - (OPTION_COUNT - 1) * OPTION_GAP) / OPTION_COUNT, tallest = 0, inner = width - 2 * OPTION_PADDING_X;
    for (int index = 0; index < OPTION_COUNT; index++) {
        float height = content_height(canvas, &options[index], inner) + footer_height(canvas, &options[index], inner);
        if (height > tallest) tallest = height;
    }
    float height = OPTION_PADDING_TOP + tallest + OPTION_PADDING_BOTTOM;
    for (int index = 0; index < OPTION_COUNT; index++)
        option_draw(canvas, wizard, &options[index], &(toolkit_rectangle_t){ body->x + index * (width + OPTION_GAP), body->y, width, height });
    float y = body->y + height + SHARED_TOP;
    y += shared_draw(canvas, body->x, y, body->width) + HINT_TOP;
    setup_hint_draw(canvas, "ic_fluent_settings_20_regular", "Change it later in Settings → System → Edition.", &(toolkit_rectangle_t){ body->x, y, body->width, 0 });
    if (wizard->answers.edition == SETUP_EDITION_WORK)
        setup_footer_note(canvas, layout, "ic_fluent_info_20_regular", "The Business edition comes with a later version. Choose personal use for now.");
}

/* The work edition needs its licence or directory step (roadmap U9), which does not exist yet. */
static int edition_can_continue(const setup_wizard_t *wizard) {
    return wizard->answers.edition == SETUP_EDITION_PERSONAL;
}

const setup_page_t setup_page_edition = {
    .title = "How will you use this computer?",
    .lead = "This decides who can change settings and install apps. You can switch later without reinstalling.",
    .draw = edition_draw, .can_continue = edition_can_continue,
};
