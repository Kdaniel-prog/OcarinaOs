/* distribution/desktop/setup_wizard/install/page_install.c — page 13: ocarina-install runs, its steps and progress bar; a failure shows the log (docs/design/setup-progress-mockup.png). */
#include "setup_wizard.h"
#include "installation.h"
#include <stdio.h>

#define COLUMN_WIDTH         720.0f
#define LOGO_SIZE            96.0f
#define LOGO_GLOW            0x594C78FFu   /* box-shadow 0 14px 40px rgba(76, 120, 255, 0.35) */
#define FAILURE_GLOW         0x59FF6373u
#define GLOW_SPREAD          40.0f
#define GLOW_DROP            14.0f
#define LOGO_BOTTOM          22.0f
#define HEADING_SIZE         34.0f
#define LEAD_SIZE            16.0f
#define LEAD_TOP             8.0f
#define BLOCK_TOP            28.0f
#define STATUS_SIZE          16.0f
#define PERCENT_SIZE         28.0f
#define STATUS_BOTTOM        10.0f
#define BAR_HEIGHT           10.0f
#define STEPS_TOP            18.0f
#define STEP_SIZE            13.5f
#define STEP_ICON_SIZE       16.0f
#define STEP_DOT_SIZE        10.0f
#define STEP_DOT_STROKE      1.5f
#define STEP_DOT_RING        4.0f
#define STEP_GAP             8.0f
#define CARD_TOP             30.0f
#define CARD_PADDING_X       22.0f
#define CARD_PADDING_Y       18.0f
#define CARD_RADIUS          12.0f
#define CARD_ICON_SIZE       44.0f
#define CARD_GAP             18.0f
#define CARD_TITLE_SIZE      15.0f
#define CARD_TITLE_BOTTOM    3.0f
#define CARD_TEXT_SIZE       15.0f
#define LOG_TEXT_SIZE        13.0f
#define BUTTONS_TOP          30.0f
#define BUTTON_HEIGHT        48.0f
#define BUTTON_WIDTH         220.0f
#define BUTTON_GAP           12.0f
#define BUTTON_TEXT_SIZE     16.0f
#define BUTTON_RADIUS        6.0f
#define TEXT_CAPACITY        320
#define SECONDS_PER_MINUTE   60
#define PERCENT_WHOLE        100.0f

static struct {
    installation_t  installation;
    setup_wizard_t *wizard;
} view;

/* The step list, in the installer's order; apps are not a step: the first start installs them (U2). */
static const char *const step_labels[INSTALLATION_STEP_COUNT] = {
    "Preparing the disk", "Copying the system", "Setting up your account", "Finishing",
};

static const char *const tip =
    "Windows games run right away: open the .exe and the Ocarina Game Layer starts it for you. Press [Ctrl]+[Alt]+[R] to hear any selected text.";

/* Called by the toolkit loop when the installer wrote or exited; a finished install opens the Done page. */
static int installer_ready(int descriptor, void *context) {
    setup_wizard_t *wizard = context;
    installation_read(&view.installation);
    if (view.installation.descriptor >= 0) return 1;
    toolkit_window_remove_source(wizard->window, descriptor);
    if (view.installation.state == INSTALLATION_DONE) wizard->requested_step = SETUP_STEP_DONE;
    return 1;
}

static void install_begin(setup_wizard_t *wizard) {
    view.wizard = wizard;
    if (installation_start(&view.installation, &wizard->answers) < 0) return;
    toolkit_window_add_source(wizard->window, &(toolkit_source_t){ view.installation.descriptor, installer_ready, wizard });
}

static void lead_text(char *text) {
    long seconds = installation_seconds_left(&view.installation);
    if (seconds < 0) snprintf(text, TEXT_CAPACITY, "This takes a few minutes. You can leave the computer alone.");
    else if (seconds < SECONDS_PER_MINUTE) snprintf(text, TEXT_CAPACITY, "Less than a minute left. You can leave the computer alone.");
    else {
        long minutes = (seconds + SECONDS_PER_MINUTE - 1) / SECONDS_PER_MINUTE;
        snprintf(text, TEXT_CAPACITY, "This takes about %ld more minute%s. You can leave the computer alone.", minutes, minutes == 1 ? "" : "s");
    }
}

static toolkit_text_t lead_style(const char *lead) {
    return (toolkit_text_t){ lead, 0, 0, LEAD_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, COLUMN_WIDTH };
}

static float hero_height(toolkit_canvas_t *canvas, const char *lead) {
    toolkit_text_t text = lead_style(lead);
    return LOGO_SIZE + LOGO_BOTTOM + toolkit_text_line_height(canvas, HEADING_SIZE) + LEAD_TOP + toolkit_text_height(canvas, &text);
}

/* The logo, or the failure icon, with its glow, then the heading and the lead; returns the y below them. */
static float hero_draw(toolkit_canvas_t *canvas, const char *heading, const char *lead, float centre, float y) {
    toolkit_rectangle_t image = { centre - LOGO_SIZE / 2, y, LOGO_SIZE, LOGO_SIZE };
    int failed = view.installation.state == INSTALLATION_FAILED;
    setup_glow_draw(canvas, &(setup_glow_t){ image, GLOW_SPREAD, GLOW_DROP, failed ? FAILURE_GLOW : LOGO_GLOW });
    if (failed) toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_dismiss_circle_24_color", image, 0 });
    else toolkit_draw_image(canvas, view.wizard->logo, &image);
    y += LOGO_SIZE + LOGO_BOTTOM;
    y += setup_centred_text(canvas, (toolkit_text_t){ heading, 0, y, HEADING_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 }, centre) + LEAD_TOP;
    toolkit_text_t text = lead_style(lead);
    text.y = y;
    return y + setup_centred_text(canvas, text, centre);
}

static int step_state(int index) {
    return index < (int)view.installation.step ? -1 : index == (int)view.installation.step;
}

static float step_width(toolkit_canvas_t *canvas, int index) {
    int state = step_state(index);
    toolkit_text_t label = { step_labels[index], 0, 0, STEP_SIZE, state > 0 ? TOOLKIT_WEIGHT_SEMIBOLD : TOOLKIT_WEIGHT_REGULAR, 0, 0 };
    return (state < 0 ? STEP_ICON_SIZE : STEP_DOT_SIZE) + STEP_GAP + toolkit_text_width(canvas, &label);
}

static void step_mark(toolkit_canvas_t *canvas, int state, float x, float middle) {
    toolkit_rectangle_t dot = { x, middle - STEP_DOT_SIZE / 2, STEP_DOT_SIZE, STEP_DOT_SIZE };
    if (state < 0) {
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_checkmark_20_regular", { x, middle - STEP_ICON_SIZE / 2, STEP_ICON_SIZE, STEP_ICON_SIZE },
                                                     TOOLKIT_COLOR_TEXT_SECONDARY });
    } else if (state > 0) {
        toolkit_rectangle_t ring = { dot.x - STEP_DOT_RING, dot.y - STEP_DOT_RING, STEP_DOT_SIZE + 2 * STEP_DOT_RING, STEP_DOT_SIZE + 2 * STEP_DOT_RING };
        toolkit_draw_box(canvas, &(toolkit_box_t){ ring, ring.width / 2, TOOLKIT_COLOR_ACCENT_TINT, NULL, 0, 0 });
        toolkit_draw_box(canvas, &(toolkit_box_t){ dot, STEP_DOT_SIZE / 2, TOOLKIT_COLOR_ACCENT, NULL, 0, 0 });
    } else toolkit_draw_box(canvas, &(toolkit_box_t){ dot, STEP_DOT_SIZE / 2, 0, NULL, TOOLKIT_COLOR_TEXT_TERTIARY, STEP_DOT_STROKE });
}

/* Done steps are ticked, the current one has an accent dot, later ones an empty circle; returns the width. */
static float step_draw(toolkit_canvas_t *canvas, int index, float x, float y) {
    int state = step_state(index);
    toolkit_color_t color = state > 0 ? TOOLKIT_COLOR_TEXT_PRIMARY : state < 0 ? TOOLKIT_COLOR_TEXT_SECONDARY : TOOLKIT_COLOR_TEXT_TERTIARY;
    step_mark(canvas, state, x, y + toolkit_text_line_height(canvas, STEP_SIZE) / 2);
    float mark = state < 0 ? STEP_ICON_SIZE : STEP_DOT_SIZE;
    toolkit_draw_text(canvas, &(toolkit_text_t){ step_labels[index], x + mark + STEP_GAP, y, STEP_SIZE, state > 0 ? TOOLKIT_WEIGHT_SEMIBOLD : TOOLKIT_WEIGHT_REGULAR,
                                                 color, 0 });
    return step_width(canvas, index);
}

/* The steps spread over the column like CSS justify-content: space-between. */
static void steps_draw(toolkit_canvas_t *canvas, float x, float y) {
    float total = 0;
    for (int index = 0; index < INSTALLATION_STEP_COUNT; index++) total += step_width(canvas, index);
    float gap = (COLUMN_WIDTH - total) / (INSTALLATION_STEP_COUNT - 1);
    for (int index = 0; index < INSTALLATION_STEP_COUNT; index++) x += step_draw(canvas, index, x, y) + gap;
}

static float progress_height(toolkit_canvas_t *canvas) {
    return toolkit_text_line_height(canvas, PERCENT_SIZE) + STATUS_BOTTOM + BAR_HEIGHT + STEPS_TOP + toolkit_text_line_height(canvas, STEP_SIZE);
}

/* "Copying the system ... 62%", the bar and the steps. */
static void progress_draw(toolkit_canvas_t *canvas, float x, float y) {
    char percent[TEXT_CAPACITY];
    snprintf(percent, sizeof(percent), "%d%%", view.installation.percent);
    toolkit_text_t number = { percent, 0, y, PERCENT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    number.x = x + COLUMN_WIDTH - toolkit_text_width(canvas, &number);
    float number_line = toolkit_text_line_height(canvas, PERCENT_SIZE), status_line = toolkit_text_line_height(canvas, STATUS_SIZE);
    toolkit_draw_text(canvas, &number);
    toolkit_draw_text(canvas, &(toolkit_text_t){ step_labels[view.installation.step], x, y + number_line - status_line, STATUS_SIZE, TOOLKIT_WEIGHT_REGULAR,
                                                 TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
    y += number_line + STATUS_BOTTOM;
    toolkit_draw_progress(canvas, &(toolkit_rectangle_t){ x, y, COLUMN_WIDTH, BAR_HEIGHT }, (float)view.installation.percent / PERCENT_WHOLE);
    steps_draw(canvas, x, y + BAR_HEIGHT + STEPS_TOP);
}

typedef struct {
    const char *icon, *title;
    float       x, y;
    float       content_height;       /* the text under the title */
} card_t;

static float card_height(toolkit_canvas_t *canvas, float content_height) {
    float content = toolkit_text_line_height(canvas, CARD_TITLE_SIZE) + CARD_TITLE_BOTTOM + content_height;
    return (content > CARD_ICON_SIZE ? content : CARD_ICON_SIZE) + 2 * CARD_PADDING_Y;
}

/* The box, the icon and the title of a card in the column; returns the area of the text under the title. */
static toolkit_rectangle_t card_frame(toolkit_canvas_t *canvas, const card_t *card) {
    float title = toolkit_text_line_height(canvas, CARD_TITLE_SIZE) + CARD_TITLE_BOTTOM, height = card_height(canvas, card->content_height);
    toolkit_draw_box(canvas, &(toolkit_box_t){ { card->x, card->y, COLUMN_WIDTH, height }, CARD_RADIUS, TOOLKIT_COLOR_CARD, NULL, TOOLKIT_COLOR_STROKE_SUBTLE, 1 });
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ card->icon, { card->x + CARD_PADDING_X, card->y + (height - CARD_ICON_SIZE) / 2, CARD_ICON_SIZE, CARD_ICON_SIZE },
                                                 TOOLKIT_COLOR_TEXT_SECONDARY });
    float text_x = card->x + CARD_PADDING_X + CARD_ICON_SIZE + CARD_GAP, top = card->y + (height - title - card->content_height) / 2;
    toolkit_draw_text(canvas, &(toolkit_text_t){ card->title, text_x, top, CARD_TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
    return (toolkit_rectangle_t){ text_x, top + title, card->x + COLUMN_WIDTH - CARD_PADDING_X - text_x, card->content_height };
}

static toolkit_text_t tip_text(void) {
    return (toolkit_text_t){ tip, 0, 0, CARD_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, COLUMN_WIDTH - 2 * CARD_PADDING_X - CARD_ICON_SIZE - CARD_GAP };
}

static void tip_draw(toolkit_canvas_t *canvas, float x, float y) {
    toolkit_text_t text = tip_text();
    toolkit_rectangle_t area = card_frame(canvas, &(card_t){ "ic_fluent_lightbulb_24_color", "Did you know?", x, y, toolkit_text_with_keys_height(canvas, &text) });
    text.x = area.x;
    text.y = area.y;
    toolkit_draw_text_with_keys(canvas, &text);
}

static int log_lines(void) {
    return view.installation.log_count > 0 ? view.installation.log_count : 1;
}

/* The installer's last log lines, so a failure can be read on the screen. */
static void log_draw(toolkit_canvas_t *canvas, float x, float y) {
    const installation_t *installation = &view.installation;
    float line = toolkit_text_line_height(canvas, LOG_TEXT_SIZE);
    toolkit_rectangle_t area = card_frame(canvas, &(card_t){ "ic_fluent_document_text_24_color", "Installer log", x, y, log_lines() * line });
    toolkit_canvas_clip(canvas, &area);
    for (int index = 0; index < log_lines(); index++) {
        const char *text = installation->log_count > 0 ? installation_log_line(installation, index) : "The installer wrote nothing.";
        toolkit_draw_text(canvas, &(toolkit_text_t){ text, area.x, area.y + index * line, LOG_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 });
    }
    toolkit_canvas_clip(canvas, NULL);
}

static void running_draw(toolkit_canvas_t *canvas, const toolkit_rectangle_t *body) {
    char lead[TEXT_CAPACITY];
    lead_text(lead);
    toolkit_text_t tip_style = tip_text();
    float tip = card_height(canvas, toolkit_text_with_keys_height(canvas, &tip_style));
    float height = hero_height(canvas, lead) + BLOCK_TOP + progress_height(canvas) + CARD_TOP + tip;
    float centre = body->x + body->width / 2, x = centre - COLUMN_WIDTH / 2;
    float y = hero_draw(canvas, "Installing OcarinaOs", lead, centre, body->y + (body->height - height) / 2) + BLOCK_TOP;
    progress_draw(canvas, x, y);
    tip_draw(canvas, x, y + progress_height(canvas) + CARD_TOP);
}

/* "Try again" runs the installer once more; "Back to the summary" leads to another disk or other answers. */
static void failure_buttons(toolkit_canvas_t *canvas, setup_wizard_t *wizard, float centre, float y) {
    toolkit_rectangle_t again = { centre - BUTTON_WIDTH - BUTTON_GAP / 2, y, BUTTON_WIDTH, BUTTON_HEIGHT };
    toolkit_rectangle_t back = { centre + BUTTON_GAP / 2, y, BUTTON_WIDTH, BUTTON_HEIGHT };
    if (toolkit_button(canvas, &(toolkit_button_t){ again, "Try again", "ic_fluent_arrow_clockwise_20_regular", TOOLKIT_BUTTON_ACCENT, BUTTON_TEXT_SIZE, BUTTON_RADIUS, 0, 1 }))
        install_begin(wizard);
    if (toolkit_button(canvas, &(toolkit_button_t){ back, "Back to the summary", NULL, TOOLKIT_BUTTON_STANDARD, BUTTON_TEXT_SIZE, BUTTON_RADIUS, 0, 0 }))
        wizard->requested_step = SETUP_STEP_SUMMARY;
}

static void failed_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const toolkit_rectangle_t *body) {
    char lead[TEXT_CAPACITY];
    snprintf(lead, sizeof(lead), "The installer stopped: %s. Your other disks were not changed.", view.installation.failure);
    float log = card_height(canvas, log_lines() * toolkit_text_line_height(canvas, LOG_TEXT_SIZE));
    float height = hero_height(canvas, lead) + CARD_TOP + log + BUTTONS_TOP + BUTTON_HEIGHT;
    float centre = body->x + body->width / 2, x = centre - COLUMN_WIDTH / 2;
    float y = hero_draw(canvas, "OcarinaOs could not be installed", lead, centre, body->y + (body->height - height) / 2) + CARD_TOP;
    log_draw(canvas, x, y);
    failure_buttons(canvas, wizard, centre, y + log + BUTTONS_TOP);
}

static void install_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout) {
    if (view.installation.state == INSTALLATION_FAILED) failed_draw(canvas, wizard, &layout->body);
    else running_draw(canvas, &layout->body);
    setup_footer_note(canvas, layout, "ic_fluent_power_24_regular", "Keep the computer plugged in. Do not turn it off.");
}

const setup_page_t setup_page_install = {
    .footer = SETUP_FOOTER_READ_ALOUD,
    .draw = install_draw, .enter = install_begin,
};
