/* distribution/desktop/setup_wizard/main.c — ocarina-setup: the full-screen first-boot wizard, a toolkit client of the compositor. */
#include "setup_wizard.h"
#include <stdio.h>

int main(void) {
    static setup_wizard_t wizard = { .step = SETUP_STEP_LANGUAGE, .requested_step = SETUP_STEP_LANGUAGE };
    setup_answers_initialize(&wizard.answers);
    wizard.logo = toolkit_image_open(SETUP_LOGO_PATH);
    toolkit_window_options_t options = { .title = "OcarinaOs Setup", .scale = setup_answers_scale(&wizard.answers), .fullscreen = 1,
                                         .handlers = { .draw = setup_wizard_draw, .key = setup_wizard_key, .context = &wizard },
                                         .app_id = "ocarina-setup" };
    toolkit_window_t *window = toolkit_window_create(&options);
    if (!window) {
        fprintf(stderr, "[setup] cannot open a window\n");
        return 1;
    }
    wizard.window = window;
    setup_accessibility_apply(&wizard);
    return toolkit_window_run(window) < 0;
}
