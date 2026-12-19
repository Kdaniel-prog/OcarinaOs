/* distribution/desktop/setup_wizard/privacy/page_privacy.c — page 10: what apps may use, saved to /etc/ocarina/privacy.conf (docs/design/setup-privacy-mockup.png). */
#include "setup_wizard.h"
#include <stddef.h>
#include <string.h>

#define SIDE_WIDTH             400.0f
#define COLUMN_GAP             24.0f
#define TOGGLE_WIDTH           78.0f
#define CAMERA_GROUP           1
#define MICROPHONE_GROUP       2
#define NOTE_TOP               12.0f
#define NOTE_PADDING_X         16.0f
#define NOTE_PADDING_Y         10.0f
#define NOTE_RADIUS            8.0f
#define NOTE_TEXT_SIZE         15.0f
#define NOTE_ICON_SIZE         20.0f
#define NOTE_ICON_GAP          12.0f
#define NOTE_STROKE            0x594CC2FFu   /* rgba(76, 194, 255, 0.35) */
#define LABEL_SIZE             14.0f
#define LABEL_BOTTOM           8.0f
#define SIDE_GAP               12.0f
#define SAMPLE_PADDING_X       24.0f
#define SAMPLE_PADDING_TOP     24.0f
#define SAMPLE_PADDING_BOTTOM  20.0f
#define SAMPLE_RADIUS          12.0f
#define SAMPLE_FILL            0xF52C2C30u   /* rgba(44, 44, 48, 0.96) */
#define SAMPLE_GAP             10.0f
#define SAMPLE_ICON_SIZE       56.0f
#define SAMPLE_TITLE_SIZE      17.0f
#define SAMPLE_TEXT_SIZE       14.0f
#define SAMPLE_SMALL_SIZE      13.0f
#define SAMPLE_ACTIONS_TOP     6.0f
#define SAMPLE_BUTTON_HEIGHT   44.0f
#define SAMPLE_BUTTON_GAP      8.0f
#define SAMPLE_BUTTON_RADIUS   6.0f
#define SAMPLE_BUTTON_TEXT     15.0f
#define SAMPLE_LINE_CAPACITY   128
#define INFO_PADDING_X         18.0f
#define INFO_PADDING_Y         16.0f
#define INFO_RADIUS            8.0f
#define INFO_STROKE            0x0DFFFFFFu
#define INFO_ICON_SIZE         26.0f
#define INFO_GAP               14.0f
#define INFO_TITLE_BOTTOM      4.0f
#define INFO_TEXT_SIZE         14.0f

static const toolkit_permission_option_t permission_options[] = {
    [SETUP_PERMISSION_ASK]    = { { "Ask every time", "ic_fluent_question_circle_20_regular" }, TOOLKIT_TONE_NEUTRAL },
    [SETUP_PERMISSION_ALLOW]  = { { "Always allow", "ic_fluent_checkmark_20_regular" }, TOOLKIT_TONE_POSITIVE },
    [SETUP_PERMISSION_NEVER]  = { { "Never", "ic_fluent_prohibited_20_regular" }, TOOLKIT_TONE_NEGATIVE },
};

#define PERMISSION_OPTION_COUNT ((int)(sizeof(permission_options) / sizeof(permission_options[0])))

typedef struct {
    setup_card_t card;
    int          group;                /* a permission picker's radio group, 0: a toggle */
} privacy_question_t;

static const privacy_question_t questions[] = {
    { { "ic_fluent_camera_24_regular", "Can apps use the camera?", "Each time an app wants to turn on the camera, you are asked first.",
        SETUP_CARD_QUESTION, 0, 0 }, CAMERA_GROUP },
    { { "ic_fluent_mic_24_regular", "Can apps use the microphone?", "Each time an app wants to listen, you are asked first.",
        SETUP_CARD_QUESTION, 0, 0 }, MICROPHONE_GROUP },
    { { "ic_fluent_location_24_regular", "Can apps see where you are?", "Turn this on if you use maps or the weather. Apps still ask first.",
        SETUP_CARD_QUESTION, TOGGLE_WIDTH, 0 }, 0 },
    { { "ic_fluent_shield_task_24_regular", "Ask me before apps open my files",
        "A window like the one on the right asks before an app opens your files, records the screen or reads your contacts.",
        SETUP_CARD_QUESTION, TOGGLE_WIDTH, 0 }, 0 },
    { { "ic_fluent_data_usage_24_regular", "Send error reports to the OcarinaOs team?", "They help us fix problems. Nothing is sent unless you turn this on.",
        SETUP_CARD_QUESTION, TOGGLE_WIDTH, 0 }, 0 },
};

#define QUESTION_COUNT ((int)(sizeof(questions) / sizeof(questions[0])))

static const char *const sample_buttons[] = { "Allow once", "Always allow", "Don’t allow" };

#define SAMPLE_BUTTON_COUNT ((int)(sizeof(sample_buttons) / sizeof(sample_buttons[0])))

/* The answer each question changes, in the order of questions[]. */
static void question_answer(setup_privacy_t *privacy, int index, setup_permission_t **permission, int **toggle) {
    setup_permission_t *permissions[] = { &privacy->camera, &privacy->microphone, NULL, NULL, NULL };
    int *toggles[] = { NULL, NULL, &privacy->location, &privacy->ask_before_files, &privacy->error_reports };
    *permission = permissions[index];
    *toggle = toggles[index];
}

static setup_card_position_t card_position(int index) {
    return index == 0 ? SETUP_CARD_FIRST : index == QUESTION_COUNT - 1 ? SETUP_CARD_LAST : SETUP_CARD_MIDDLE;
}

static float question_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, int index, const toolkit_rectangle_t *column) {
    setup_card_t card = questions[index].card;
    setup_permission_t *permission;
    int *toggle;
    question_answer(&wizard->answers.privacy, index, &permission, &toggle);
    if (permission) card.below = toolkit_permission_choice_height();
    float height = setup_card_height(canvas, &card, column->width);
    toolkit_rectangle_t control = setup_card_draw(canvas, &card, &(toolkit_rectangle_t){ column->x, column->y, column->width, height }, card_position(index));
    if (permission) {
        int selected = (int)*permission;
        toolkit_permission_choice(canvas, &(toolkit_permission_choice_t){ control.x, control.y, permission_options, PERMISSION_OPTION_COUNT, &selected,
                                                                         questions[index].group });
        *permission = (setup_permission_t)selected;
    } else toolkit_toggle(canvas, &(toolkit_toggle_t){ control, toggle, 0 });
    return height;
}

static void defaults_note(toolkit_canvas_t *canvas, float x, float y, float width) {
    toolkit_text_t text = { "These are the defaults for all apps. Later, set each app in Settings → Privacy & permissions.", x + NOTE_PADDING_X + NOTE_ICON_SIZE + NOTE_ICON_GAP,
                            y + NOTE_PADDING_Y, NOTE_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY,
                            width - 2 * NOTE_PADDING_X - NOTE_ICON_SIZE - NOTE_ICON_GAP };
    float height = toolkit_text_height(canvas, &text) + 2 * NOTE_PADDING_Y;
    toolkit_draw_box(canvas, &(toolkit_box_t){ { x, y, width, height }, NOTE_RADIUS, TOOLKIT_COLOR_ACCENT_TINT, NULL, NOTE_STROKE, 1 });
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_settings_20_regular", { x + NOTE_PADDING_X, y + (height - NOTE_ICON_SIZE) / 2, NOTE_ICON_SIZE, NOTE_ICON_SIZE },
                                                 TOOLKIT_COLOR_TEXT_PRIMARY });
    toolkit_draw_text(canvas, &text);
}

/* Wraps at spaces and centres each line like text-align: center; returns the height, drawing only when asked. */
static float centred_text(toolkit_canvas_t *canvas, const toolkit_text_t *text, int draw) {
    char line[SAMPLE_LINE_CAPACITY];
    toolkit_text_t piece = *text;
    piece.text = line;
    piece.maximum_width = 0;
    float line_height = toolkit_text_line_height(canvas, text->size), height = 0;
    for (const char *rest = text->text; *rest; height += line_height) {
        size_t fitting = 0;
        for (const char *space = rest;; space++) {
            space = strchr(space, ' ');
            size_t candidate = space ? (size_t)(space - rest) : strlen(rest);
            if (candidate >= sizeof(line)) break;
            memcpy(line, rest, candidate);
            line[candidate] = '\0';
            if (fitting && toolkit_text_width(canvas, &piece) > text->maximum_width) break;
            fitting = candidate;
            if (!space) break;
        }
        if (!fitting) break;
        line[fitting] = '\0';
        piece.x = text->x + (text->maximum_width - toolkit_text_width(canvas, &piece)) / 2;
        piece.y = text->y + height;
        if (draw) toolkit_draw_text(canvas, &piece);
        for (rest += fitting; *rest == ' '; rest++) {}
    }
    return height;
}

/* A picture of the prompt apps show, so its buttons are drawn, not live controls. */
static void sample_button_draw(toolkit_canvas_t *canvas, int index, const toolkit_rectangle_t *button) {
    int accent = index == 0;
    toolkit_draw_box(canvas, &(toolkit_box_t){ *button, SAMPLE_BUTTON_RADIUS, accent ? TOOLKIT_COLOR_ACCENT : TOOLKIT_COLOR_CONTROL, NULL,
                                               accent ? 0 : TOOLKIT_COLOR_STROKE_CONTROL, 1 });
    toolkit_text_t label = { sample_buttons[index], button->x, button->y + (button->height - toolkit_text_line_height(canvas, SAMPLE_BUTTON_TEXT)) / 2,
                             SAMPLE_BUTTON_TEXT, accent ? TOOLKIT_WEIGHT_SEMIBOLD : TOOLKIT_WEIGHT_REGULAR,
                             accent ? TOOLKIT_COLOR_TEXT_ON_ACCENT : TOOLKIT_COLOR_TEXT_PRIMARY, button->width };
    centred_text(canvas, &label, 1);
}

static float sample_buttons_draw(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area, int draw) {
    float y = area->y;
    for (int index = 0; index < SAMPLE_BUTTON_COUNT; index++, y += SAMPLE_BUTTON_HEIGHT + SAMPLE_BUTTON_GAP)
        if (draw) sample_button_draw(canvas, index, &(toolkit_rectangle_t){ area->x, y, area->width, SAMPLE_BUTTON_HEIGHT });
    return y - SAMPLE_BUTTON_GAP - area->y;
}

/* The column of .permission-prompt-sample: icon, question, reason, buttons, note; returns its height. */
static float sample_content(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area, int draw) {
    float y = area->y;
    if (draw) toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_video_48_color", { area->x + (area->width - SAMPLE_ICON_SIZE) / 2, y, SAMPLE_ICON_SIZE, SAMPLE_ICON_SIZE }, 0 });
    y += SAMPLE_ICON_SIZE + SAMPLE_GAP;
    y += centred_text(canvas, &(toolkit_text_t){ "“Video calls” wants to use your camera", area->x, y, SAMPLE_TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD,
                                                 TOOLKIT_COLOR_TEXT_PRIMARY, area->width }, draw) + SAMPLE_GAP;
    y += centred_text(canvas, &(toolkit_text_t){ "It needs the camera to show you to the person you are calling.", area->x, y, SAMPLE_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR,
                                                 TOOLKIT_COLOR_TEXT_SECONDARY, area->width }, draw) + SAMPLE_GAP + SAMPLE_ACTIONS_TOP;
    y += sample_buttons_draw(canvas, &(toolkit_rectangle_t){ area->x, y, area->width, 0 }, draw) + SAMPLE_GAP;
    y += centred_text(canvas, &(toolkit_text_t){ "Your answer counts for this app only.", area->x, y, SAMPLE_SMALL_SIZE, TOOLKIT_WEIGHT_REGULAR,
                                                 TOOLKIT_COLOR_TEXT_SECONDARY, area->width }, draw);
    return y - area->y;
}

static float sample_draw(toolkit_canvas_t *canvas, float x, float y, float width) {
    toolkit_rectangle_t content = { x + SAMPLE_PADDING_X, y + SAMPLE_PADDING_TOP, width - 2 * SAMPLE_PADDING_X, 0 };
    float height = SAMPLE_PADDING_TOP + sample_content(canvas, &content, 0) + SAMPLE_PADDING_BOTTOM;
    toolkit_draw_box(canvas, &(toolkit_box_t){ { x, y, width, height }, SAMPLE_RADIUS, SAMPLE_FILL, NULL, TOOLKIT_COLOR_STROKE_CONTROL, 1 });
    sample_content(canvas, &content, 1);
    return height;
}

static void info_card(toolkit_canvas_t *canvas, float x, float y, float width) {
    float text_x = x + INFO_PADDING_X + INFO_ICON_SIZE + INFO_GAP, text_width = x + width - INFO_PADDING_X - text_x;
    toolkit_text_t title = { "No ads, no selling", text_x, y + INFO_PADDING_Y, INFO_TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, text_width };
    toolkit_text_t text = { "OcarinaOs shows no ads and never sells what you do on this computer.", text_x, 0, INFO_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR,
                            TOOLKIT_COLOR_TEXT_SECONDARY, text_width };
    float title_height = toolkit_text_height(canvas, &title);
    float height = 2 * INFO_PADDING_Y + title_height + INFO_TITLE_BOTTOM + toolkit_text_height(canvas, &text);
    toolkit_draw_box(canvas, &(toolkit_box_t){ { x, y, width, height }, INFO_RADIUS, TOOLKIT_COLOR_CARD, NULL, INFO_STROKE, 1 });
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_lock_shield_48_color", { x + INFO_PADDING_X, y + INFO_PADDING_Y, INFO_ICON_SIZE, INFO_ICON_SIZE }, 0 });
    toolkit_draw_text(canvas, &title);
    text.y = title.y + title_height + INFO_TITLE_BOTTOM;
    toolkit_draw_text(canvas, &text);
}

static void privacy_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout) {
    const toolkit_rectangle_t *body = &layout->body;
    toolkit_rectangle_t column = { body->x, body->y, body->width - SIDE_WIDTH - COLUMN_GAP, 0 };
    for (int index = 0; index < QUESTION_COUNT; index++) column.y += question_draw(canvas, wizard, index, &column) + SETUP_CARD_GROUP_GAP;
    defaults_note(canvas, column.x, column.y - SETUP_CARD_GROUP_GAP + NOTE_TOP, column.width);
    float side_x = body->x + body->width - SIDE_WIDTH, y = body->y;
    y += toolkit_draw_text(canvas, &(toolkit_text_t){ "This is how an app asks", side_x, y, LABEL_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 }) + LABEL_BOTTOM;
    y += sample_draw(canvas, side_x, y, SIDE_WIDTH) + SIDE_GAP;
    info_card(canvas, side_x, y, SIDE_WIDTH);
}

const setup_page_t setup_page_privacy = {
    .title = "Choose what apps may use",
    .lead = "We picked safe answers for you. Apps always ask before they use your camera, microphone or files.",
    .draw = privacy_draw,
};
