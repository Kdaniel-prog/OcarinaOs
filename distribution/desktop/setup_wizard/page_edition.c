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
    toolkit_text_t text;              /* position, size and colour; the feature brings the words */
    float          icon_size, icon_gap;
} feature_style_t;

/* An icon in front of a line of text; returns the line's height. */
static float feature_draw(toolkit_canvas_t *canvas, const feature_t *feature, const feature_style_t *style) {
    float line = toolkit_text_line_height(canvas, style->text.size), icon = style->icon_size;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ feature->icon, { style->text.x, style->text.y + (line - icon) / 2, icon, icon }, style->text.color });
    toolkit_text_t text = style->text;
    text.text = feature->text;
    text.x += icon + style->icon_gap;
    toolkit_draw_text(canvas, &text);
    return line > icon ? line : icon;
}

static toolkit_text_t description(const option_t *option, float x, float width) {
    return (toolkit_text_t){ option->text, x, 0, TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, width };
}

/* Height of the icon, title, description and features, without the footer. */
static float content_height(toolkit_canvas_t *canvas, const option_t *option, float width) {
    toolkit_text_t text = description(option, 0, width);
    float feature = toolkit_text_line_height(canvas, TEXT_SIZE) > FEATURE_ICON_SIZE ? toolkit_text_line_height(canvas, TEXT_SIZE) : FEATURE_ICON_SIZE;
    return ICON_SIZE + OPTION_SPACING + toolkit_text_line_height(canvas, TITLE_SIZE) + OPTION_SPACING + toolkit_text_height(canvas, &text) +
           OPTION_SPACING + FEATURES_TOP + FEATURE_COUNT * feature + (FEATURE_COUNT - 1) * FEATURE_GAP;
}

static float footer_height(toolkit_canvas_t *canvas) {
    return OPTION_SPACING + FOOTER_PADDING_TOP + toolkit_text_line_height(canvas, FOOTER_TEXT_SIZE);
}

static float title_draw(toolkit_canvas_t *canvas, const option_t *option, float x, float y) {
    toolkit_text_t title = { option->title, x, y, TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    float line = toolkit_text_line_height(canvas, TITLE_SIZE);
    toolkit_draw_text(canvas, &title);
    setup_pill_draw(canvas, &(setup_pill_t){ option->pill, x + toolkit_text_width(canvas, &title) + PILL_GAP, y + (line - setup_pill_height(canvas)) / 2,
                                             option->pill_style });
    return line;
}

static void content_draw(toolkit_canvas_t *canvas, const option_t *option, const toolkit_rectangle_t *card) {
    float x = card->x + OPTION_PADDING_X, width = card->width - 2 * OPTION_PADDING_X, y = card->y + OPTION_PADDING_TOP;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ option->icon, { x, y, ICON_SIZE, ICON_SIZE }, 0 });
    y += ICON_SIZE + OPTION_SPACING;
    y += title_draw(canvas, option, x, y) + OPTION_SPACING;
    toolkit_text_t text = description(option, x, width);
    text.y = y;
    y += toolkit_draw_text(canvas, &text) + OPTION_SPACING + FEATURES_TOP;
    for (int index = 0; index < FEATURE_COUNT; index++) {
        feature_style_t style = { { NULL, x, y, TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, 0 }, FEATURE_ICON_SIZE, FEATURE_ICON_GAP };
        y += feature_draw(canvas, &option->features[index], &style) + FEATURE_GAP;
    }
    float footer_top = card->y + card->height - OPTION_PADDING_BOTTOM - footer_height(canvas) + OPTION_SPACING;
    toolkit_draw_box(canvas, &(toolkit_box_t){ { x, footer_top, width, 1 }, 0, TOOLKIT_COLOR_STROKE_SUBTLE, NULL, 0, 0 });
    feature_style_t footer = { { NULL, x, footer_top + FOOTER_PADDING_TOP, FOOTER_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 },
                               FOOTER_ICON_SIZE, FOOTER_ICON_GAP };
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

static float shared_draw(toolkit_canvas_t *canvas, float x, float y, float width) {
    float line = toolkit_text_line_height(canvas, TEXT_SIZE), chip = line + 2 * CHIP_PADDING_Y, height = chip + 2 * SHARED_PADDING_Y;
    toolkit_draw_box(canvas, &(toolkit_box_t){ { x, y, width, height }, SHARED_RADIUS, TOOLKIT_COLOR_CARD, NULL, SHARED_STROKE, 1 });
    toolkit_text_t title = { "Both include", x + SHARED_PADDING_X, y + SHARED_PADDING_Y + CHIP_PADDING_Y, TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD,
                             TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
    toolkit_draw_text(canvas, &title);
    float chip_x = title.x + toolkit_text_width(canvas, &title) + SHARED_GAP;
    for (size_t index = 0; index < sizeof(shared_features) / sizeof(shared_features[0]); index++) {
        feature_style_t label = { { shared_features[index].text, 0, 0, TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, 0 },
                                  CHIP_ICON_SIZE, CHIP_ICON_GAP };
        float chip_width = 2 * CHIP_PADDING_X + CHIP_ICON_SIZE + CHIP_ICON_GAP + toolkit_text_width(canvas, &label.text);
        toolkit_draw_box(canvas, &(toolkit_box_t){ { chip_x, y + SHARED_PADDING_Y, chip_width, chip }, CHIP_RADIUS, CHIP_FILL, NULL, 0, 0 });
        label.text.x = chip_x + CHIP_PADDING_X;
        label.text.y = y + SHARED_PADDING_Y + CHIP_PADDING_Y;
        feature_draw(canvas, &shared_features[index], &label);
        chip_x += chip_width + SHARED_GAP;
    }
    return height;
}

static void edition_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout) {
    const toolkit_rectangle_t *body = &layout->body;
    float width = (body->width - (OPTION_COUNT - 1) * OPTION_GAP) / OPTION_COUNT, tallest = 0;
    for (int index = 0; index < OPTION_COUNT; index++) {
        float height = content_height(canvas, &options[index], width - 2 * OPTION_PADDING_X);
        if (height > tallest) tallest = height;
    }
    float height = OPTION_PADDING_TOP + tallest + footer_height(canvas) + OPTION_PADDING_BOTTOM;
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
