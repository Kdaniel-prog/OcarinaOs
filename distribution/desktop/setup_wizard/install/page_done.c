/* distribution/desktop/setup_wizard/install/page_done.c — page 14: installed; restart now (reboot(2)) or later (docs/design/setup-done-mockup.png). */
#include "setup_wizard.h"
#include "apps/apps.h"
#include "disk/disk.h"
#include <stdio.h>
#include <sys/reboot.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define ICON_SIZE            112.0f
#define ICON_GLOW            0x596CCB5Fu   /* drop-shadow(0 10px 30px rgba(108, 203, 95, 0.35)) */
#define ICON_GLOW_SPREAD     30.0f
#define ICON_GLOW_DROP       10.0f
#define ICON_BOTTOM          18.0f
#define HEADING_SIZE         34.0f
#define LEAD_SIZE            16.0f
#define LEAD_TOP             8.0f
#define LEAD_WIDTH           1000.0f
#define CARDS_TOP            28.0f
#define CARDS_WIDTH          760.0f
#define CARD_COUNT           3
#define CARD_GAP             12.0f
#define CARD_PADDING_X       16.0f
#define CARD_PADDING_Y       14.0f
#define CARD_RADIUS          10.0f
#define CARD_ICON_SIZE       28.0f
#define CARD_ICON_GAP        12.0f
#define CARD_TITLE_SIZE      15.0f
#define CARD_DETAIL_SIZE     12.8f
#define ACTIONS_TOP          30.0f
#define BUTTON_HEIGHT        48.0f
#define BUTTON_WIDTH         180.0f
#define BUTTON_GAP           12.0f
#define BUTTON_TEXT_SIZE     16.0f
#define BUTTON_RADIUS        6.0f
#define TEXT_CAPACITY        160
#define MEGABYTE             1000000ull

typedef struct {
    const char *icon;
    char        title[TEXT_CAPACITY], detail[TEXT_CAPACITY];
} done_card_t;

/* What was installed where, who the computer belongs to, and which apps the first start installs. */
static void cards_describe(const setup_answers_t *answers, done_card_t cards[CARD_COUNT]) {
    char size[SETUP_SIZE_TEXT_CAPACITY], names[SETUP_NAMES_CAPACITY];
    const setup_disk_t *disk = setup_disk_find(answers->disk);
    uint64_t root = 0;
    for (int index = 0; index < answers->partition_plan.count; index++)
        if (answers->partition_plan.partitions[index].mount == SETUP_MOUNT_ROOT) root = answers->partition_plan.partitions[index].size;
    setup_partition_size_text(root, size, sizeof(size));
    cards[0] = (done_card_t){ "ic_fluent_hard_drive_24_regular", "", "" };
    snprintf(cards[0].title, TEXT_CAPACITY, "%s", disk ? disk->model : answers->disk);
    snprintf(cards[0].detail, TEXT_CAPACITY, "OcarinaOs ( / ) · %s", size);
    cards[1] = (done_card_t){ "ic_fluent_person_24_color", "", "" };
    snprintf(cards[1].title, TEXT_CAPACITY, "%s", answers->account.full_name[0] ? answers->account.full_name : "Administrator");
    snprintf(cards[1].detail, TEXT_CAPACITY, "Administrator · %s", answers->edition == SETUP_EDITION_WORK ? "work use" : "personal use");
    int count = setup_apps_count(answers->apps);
    cards[2] = (done_card_t){ "ic_fluent_apps_24_regular", "", "" };
    setup_apps_names(answers->apps, names, sizeof(names));
    if (count == 0) snprintf(cards[2].title, TEXT_CAPACITY, "No apps chosen");
    else snprintf(cards[2].title, TEXT_CAPACITY, "%d app%s at the first start", count, count == 1 ? "" : "s");
    snprintf(cards[2].detail, TEXT_CAPACITY, "%s", count == 0 ? "Add apps later in Store" : names);
}

static float card_height(toolkit_canvas_t *canvas) {
    return 2 * CARD_PADDING_Y + toolkit_text_line_height(canvas, CARD_TITLE_SIZE) + toolkit_text_line_height(canvas, CARD_DETAIL_SIZE);
}

static void card_draw(toolkit_canvas_t *canvas, const done_card_t *card, const toolkit_rectangle_t *area) {
    toolkit_draw_box(canvas, &(toolkit_box_t){ *area, CARD_RADIUS, TOOLKIT_COLOR_CARD, NULL, TOOLKIT_COLOR_STROKE_SUBTLE, 1 });
    float x = area->x + CARD_PADDING_X, middle = area->y + area->height / 2;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ card->icon, { x, middle - CARD_ICON_SIZE / 2, CARD_ICON_SIZE, CARD_ICON_SIZE }, TOOLKIT_COLOR_TEXT_PRIMARY });
    x += CARD_ICON_SIZE + CARD_ICON_GAP;
    toolkit_canvas_clip(canvas, &(toolkit_rectangle_t){ x, area->y, area->x + area->width - CARD_PADDING_X - x, area->height });
    float y = area->y + CARD_PADDING_Y;
    y += toolkit_draw_text(canvas, &(toolkit_text_t){ card->title, x, y, CARD_TITLE_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
    toolkit_draw_text(canvas, &(toolkit_text_t){ card->detail, x, y, CARD_DETAIL_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 });
    toolkit_canvas_clip(canvas, NULL);
}

/* reboot(2) after sync; the kernel syncs every mount again, so the new volumes are clean. */
static void restart_now(void) {
    printf("[setup] restarting\n");
    fflush(stdout);
    sync();
    if (reboot(RB_AUTOBOOT) < 0) perror("[setup] reboot");
}

static void actions_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, float centre, float y) {
    toolkit_rectangle_t now = { centre - BUTTON_WIDTH - BUTTON_GAP / 2, y, BUTTON_WIDTH, BUTTON_HEIGHT };
    toolkit_rectangle_t later = { centre + BUTTON_GAP / 2, y, BUTTON_WIDTH, BUTTON_HEIGHT };
    if (toolkit_button(canvas, &(toolkit_button_t){ now, "Restart now", "ic_fluent_arrow_clockwise_20_regular", TOOLKIT_BUTTON_ACCENT, BUTTON_TEXT_SIZE, BUTTON_RADIUS, 0, 1 }))
        restart_now();
    if (toolkit_button(canvas, &(toolkit_button_t){ later, "Restart later", NULL, TOOLKIT_BUTTON_STANDARD, BUTTON_TEXT_SIZE, BUTTON_RADIUS, 0, 0 })) {
        printf("[setup] closed: restart later\n");
        fflush(stdout);
        toolkit_window_close(wizard->window);
    }
}

static const char *const lead = "OcarinaOs is installed. Remove the USB stick or disc you started from, then restart: the computer starts OcarinaOs from its disk.";

static void done_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout) {
    const toolkit_rectangle_t *body = &layout->body;
    toolkit_text_t lead_text = { lead, 0, 0, LEAD_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, body->width < LEAD_WIDTH ? body->width : LEAD_WIDTH };
    float height = ICON_SIZE + ICON_BOTTOM + toolkit_text_line_height(canvas, HEADING_SIZE) + LEAD_TOP + toolkit_text_height(canvas, &lead_text) +
                   CARDS_TOP + card_height(canvas) + ACTIONS_TOP + BUTTON_HEIGHT;
    float centre = body->x + body->width / 2, y = body->y + (body->height - height) / 2;
    toolkit_rectangle_t icon = { centre - ICON_SIZE / 2, y, ICON_SIZE, ICON_SIZE };
    setup_glow_draw(canvas, &(setup_glow_t){ icon, ICON_GLOW_SPREAD, ICON_GLOW_DROP, ICON_GLOW });
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_checkmark_circle_48_color", icon, 0 });
    y += ICON_SIZE + ICON_BOTTOM;
    y += setup_centred_text(canvas, (toolkit_text_t){ "All done!", 0, y, HEADING_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 }, centre) + LEAD_TOP;
    lead_text.y = y;
    y += setup_centred_text(canvas, lead_text, centre) + CARDS_TOP;
    done_card_t cards[CARD_COUNT];
    cards_describe(&wizard->answers, cards);
    float width = (CARDS_WIDTH - (CARD_COUNT - 1) * CARD_GAP) / CARD_COUNT, x = centre - CARDS_WIDTH / 2;
    for (int index = 0; index < CARD_COUNT; index++)
        card_draw(canvas, &cards[index], &(toolkit_rectangle_t){ x + index * (width + CARD_GAP), y, width, card_height(canvas) });
    actions_draw(canvas, wizard, centre, y + card_height(canvas) + ACTIONS_TOP);
    setup_footer_note(canvas, layout, "ic_fluent_info_20_regular", "Every choice can be changed later in Settings.");
}

/* Enter is "Restart now", the page's accent button. */
static int done_key(setup_wizard_t *wizard, const toolkit_key_t *key) {
    (void)wizard;
    if (key->keysym != XKB_KEY_Return && key->keysym != XKB_KEY_KP_Enter) return 0;
    restart_now();
    return 1;
}

const setup_page_t setup_page_done = {
    .footer = SETUP_FOOTER_READ_ALOUD,
    .draw = done_draw, .key = done_key,
};
