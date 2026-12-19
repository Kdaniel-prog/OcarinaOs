/* distribution/desktop/setup_wizard/navigation.c — the page table, Back and Next, and the toolkit's draw and key handlers (docs/desktop/setup-wizard.md). */
#include "setup_wizard.h"
#include <stdio.h>
#include <xkbcommon/xkbcommon-keysyms.h>

/* One row per page, indexed by its sidebar step. */
static const setup_page_t *const pages[SETUP_STEP_COUNT] = {
    [SETUP_STEP_LANGUAGE]  = &setup_page_language,
    [SETUP_STEP_TEXT_SIZE] = &setup_page_accessibility,
    [SETUP_STEP_KEYBOARD]  = &setup_page_keyboard,
    [SETUP_STEP_TIME_ZONE] = &setup_page_time_zone,
    [SETUP_STEP_DATE_TIME] = &setup_page_date_time,
    [SETUP_STEP_NETWORK]   = &setup_page_network,
    [SETUP_STEP_EDITION]   = &setup_page_edition,
    [SETUP_STEP_DISK]      = &setup_page_disk,
    [SETUP_STEP_ACCOUNT]   = &setup_page_account,
    [SETUP_STEP_PRIVACY]   = &setup_page_privacy,
    [SETUP_STEP_APPS]      = &setup_page_apps,
    [SETUP_STEP_SUMMARY]   = &setup_page_summary,
    [SETUP_STEP_INSTALL]   = &setup_page_install,
    [SETUP_STEP_DONE]      = &setup_page_done,
};

static const char *const step_names[SETUP_STEP_COUNT] = {
    "Language", "Text size and voice", "Keyboard", "Time zone", "Date and time", "Network", "Personal or work",
    "Disk", "Account", "Privacy", "Apps", "Summary", "Install", "Done",
};

const char *setup_step_name(setup_step_t step) {
    return step_names[step];
}

const setup_page_t *setup_page(setup_step_t step) {
    return step < SETUP_STEP_COUNT ? pages[step] : NULL;
}

setup_step_t setup_neighbour_step(const setup_wizard_t *wizard, int direction) {
    for (int step = (int)wizard->step + direction; step >= 0 && step < SETUP_STEP_COUNT; step += direction)
        if (pages[step]) return (setup_step_t)step;
    return SETUP_STEP_COUNT;
}

int setup_can_continue(const setup_wizard_t *wizard) {
    const setup_page_t *page = pages[wizard->step];
    return !page->can_continue || page->can_continue(wizard);
}

void setup_page_heading(const setup_wizard_t *wizard, const char **title, const char **lead) {
    const setup_page_t *page = pages[wizard->step];
    *title = page->title;
    *lead = page->lead;
    if (page->heading) page->heading(wizard, title, lead);
}

/* Leaves the old page and saves the answers, so each page's choices reach /etc as soon as the user moves on. */
static void navigation_apply(setup_wizard_t *wizard) {
    if (wizard->requested_step == wizard->step || !pages[wizard->requested_step]) return;
    const setup_page_t *page = pages[wizard->step];
    if (page->leave) page->leave(wizard);
    setup_accessibility_apply(wizard);
    setup_answers_save(&wizard->answers);
    wizard->step = wizard->requested_step;
    wizard->entered = 0;
}

static void page_enter(toolkit_canvas_t *canvas, setup_wizard_t *wizard) {
    const setup_page_t *page = pages[wizard->step];
    toolkit_focus_reset(canvas);
    if (page->enter) page->enter(wizard);
    wizard->entered = 1;
    printf("[setup] page %d: %s\n", (int)wizard->step + 1, step_names[wizard->step]);
    fflush(stdout);
}

void setup_wizard_draw(toolkit_canvas_t *canvas, void *context) {
    setup_wizard_t *wizard = context;
    navigation_apply(wizard);
    if (!wizard->entered) page_enter(canvas, wizard);
    setup_layout_t layout = setup_frame_draw(canvas, wizard);
    pages[wizard->step]->draw(canvas, wizard, &layout);
    setup_frame_controls_draw(canvas, wizard, &layout);
}

static int is_enter(const toolkit_key_t *key) {
    return key->keysym == XKB_KEY_Return || key->keysym == XKB_KEY_KP_Enter;
}

/* The page sees a key first; then Enter is Next (or Install) and Ctrl+Alt+R reads the page aloud. */
int setup_wizard_key(const toolkit_key_t *key, void *context) {
    setup_wizard_t *wizard = context;
    const setup_page_t *page = pages[wizard->step];
    if (page->key && page->key(wizard, key)) return 1;
    if (key->control && key->alt && (key->keysym == XKB_KEY_r || key->keysym == XKB_KEY_R)) { setup_read_aloud(wizard); return 1; }
    if (!is_enter(key) || page->footer == SETUP_FOOTER_READ_ALOUD) return 0;
    setup_step_t next = setup_neighbour_step(wizard, 1);
    if (next != SETUP_STEP_COUNT && setup_can_continue(wizard)) wizard->requested_step = next;
    return 1;
}
