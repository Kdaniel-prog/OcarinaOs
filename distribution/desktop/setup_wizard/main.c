/* distribution/desktop/setup_wizard/main.c — ocarina-setup: the full-screen first-boot wizard, a toolkit client of the compositor. */
#include "setup_wizard.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

/* Init's readiness pipe (ready=notify), kept from the installer setup starts; -1 when init gave none. */
static int readiness_descriptor_take(void) {
    const char *descriptor_text = getenv("OCARINA_READY_FD");
    if (!descriptor_text) return -1;
    int descriptor = atoi(descriptor_text);
    if (fcntl(descriptor, F_SETFD, FD_CLOEXEC) < 0) return -1;
    return descriptor;
}

/* Setup is over: init starts the desktop and the taskbar, which wait for it (docs/desktop/setup-wizard.md#services). */
static void setup_finished_notify(int descriptor) {
    if (descriptor < 0) return;
    if (write(descriptor, "\n", 1) != 1) perror("[setup] cannot tell init that setup is over");
    close(descriptor);
}

int main(void) {
    static setup_wizard_t wizard = { .step = SETUP_STEP_LANGUAGE, .requested_step = SETUP_STEP_LANGUAGE };
    int readiness_descriptor = readiness_descriptor_take();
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
    if (toolkit_window_run(window) < 0) return 1;
    setup_finished_notify(readiness_descriptor);
    return 0;
}
