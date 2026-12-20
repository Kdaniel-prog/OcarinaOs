/* distribution/desktop/toolkit/accessibility.c — text size, high contrast and read aloud from /etc/ocarina/accessibility.conf (docs/desktop/shell.md#accessibility). */
#include "toolkit_private.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <unistd.h>

#define SETTINGS_DIRECTORY  "/etc/ocarina"
#define SETTINGS_FILE_NAME  "accessibility.conf"
#define SETTINGS_PATH       SETTINGS_DIRECTORY "/" SETTINGS_FILE_NAME
#define SETTINGS_LANGUAGE   "en"
#define SETTINGS_VARIANT    "f1"
#define DEFAULT_TEXT_SCALE  1.25f
#define EVENT_BUFFER_SIZE   1024

typedef struct {
    float scale, speed;
    int   read_aloud, high_contrast;
    char  variant[TOOLKIT_VARIANT_CAPACITY];
} accessibility_t;

static int yes(const char *value) {
    return strcmp(value, "yes") == 0;
}

static void accessibility_read(accessibility_t *settings) {
    *settings = (accessibility_t){ .scale = DEFAULT_TEXT_SCALE, .speed = 1.0f };
    snprintf(settings->variant, sizeof(settings->variant), "%s", SETTINGS_VARIANT);
    FILE *file = fopen(SETTINGS_PATH, "re");
    if (!file) return;
    char line[128];
    while (fgets(line, sizeof(line), file)) {
        line[strcspn(line, "\r\n")] = 0;
        char *value = strchr(line, '=');
        if (!value) continue;
        *value++ = 0;
        if (strcmp(line, "text_scale") == 0) settings->scale = strtof(value, NULL);
        else if (strcmp(line, "speech_speed") == 0) settings->speed = strtof(value, NULL);
        else if (strcmp(line, "read_aloud") == 0) settings->read_aloud = yes(value);
        else if (strcmp(line, "high_contrast") == 0) settings->high_contrast = yes(value);
        else if (strcmp(line, "voice") == 0 && value[0]) snprintf(settings->variant, sizeof(settings->variant), "%s", value);
    }
    fclose(file);
}

static void accessibility_apply(toolkit_window_t *window) {
    accessibility_t settings;
    accessibility_read(&settings);
    toolkit_window_set_scale(window, settings.scale);
    toolkit_window_set_high_contrast(window, settings.high_contrast);
    toolkit_window_set_voice(window, &(toolkit_voice_t){ SETTINGS_LANGUAGE, settings.variant, settings.speed > 0 ? settings.speed : 1.0f, settings.read_aloud });
}

/* Settings replaced or rewrote a file in /etc/ocarina: apply ours again when it was the one. */
static int accessibility_changed(int descriptor, void *context) {
    char buffer[EVENT_BUFFER_SIZE] __attribute__((aligned(__alignof__(struct inotify_event))));
    int ours = 0;
    ssize_t length;
    while ((length = read(descriptor, buffer, sizeof(buffer))) > 0)
        for (char *cursor = buffer; cursor < buffer + length;) {
            const struct inotify_event *event = (const struct inotify_event *)cursor;
            if (event->len && strcmp(event->name, SETTINGS_FILE_NAME) == 0) ours = 1;
            cursor += sizeof(*event) + event->len;
        }
    if (ours) accessibility_apply(context);
    return ours;
}

void toolkit_window_follow_accessibility(toolkit_window_t *window) {
    accessibility_apply(window);
    int watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (watch < 0) return;
    if (inotify_add_watch(watch, SETTINGS_DIRECTORY, IN_CLOSE_WRITE | IN_MOVED_TO) < 0 ||
        toolkit_window_add_source(window, &(toolkit_source_t){ watch, accessibility_changed, window }) < 0)
        close(watch);
}
