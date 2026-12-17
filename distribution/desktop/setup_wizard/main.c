/* distribution/desktop/setup_wizard/main.c — ocarina-setup: the full-screen first-boot wizard, a toolkit client of the compositor. */
#include "setup_wizard.h"
#include <stdio.h>

static void wizard_draw(toolkit_canvas_t *canvas, void *context) {
    setup_wizard_t *wizard = context;
    setup_layout_t layout = setup_frame_draw(canvas, wizard);
    if (wizard->shown_step != (int)wizard->step) {
        wizard->shown_step = (int)wizard->step;
        printf("[setup] page %d: %s\n", wizard->shown_step + 1, setup_step_name(wizard->step));
        fflush(stdout);
    }
    switch (wizard->step) {
    case SETUP_STEP_LANGUAGE: setup_language_draw(canvas, wizard, &layout); break;
    default: break;
    }
}

static int wizard_key(const toolkit_key_t *key, void *context) {
    setup_wizard_t *wizard = context;
    switch (wizard->step) {
    case SETUP_STEP_LANGUAGE: return setup_language_key(wizard, key);
    default: return 0;
    }
}

int main(void) {
    static setup_wizard_t wizard = { .shown_step = -1 };
    wizard.logo = toolkit_image_open(SETUP_LOGO_PATH);
    toolkit_window_options_t options = { "OcarinaOs Setup", 0, 1, { wizard_draw, wizard_key, &wizard } };
    toolkit_window_t *window = toolkit_window_create(&options);
    if (!window) {
        fprintf(stderr, "[setup] cannot open a window\n");
        return 1;
    }
    return toolkit_window_run(window) < 0;
}
