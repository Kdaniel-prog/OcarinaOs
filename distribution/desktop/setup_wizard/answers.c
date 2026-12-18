/* distribution/desktop/setup_wizard/answers.c — the wizard's answers and the key=value files the installed system reads (docs/desktop/setup-wizard.md#answers). */
#include "setup_wizard.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define FILE_CAPACITY      256
#define NEW_SUFFIX         ".new"
#define FILE_MODE          0644

typedef struct {
    const char *path;
    int (*format)(const setup_answers_t *answers, char *buffer, size_t capacity);   /* the file's text, as snprintf */
} answer_file_t;

static const float text_scales[] = {
    [SETUP_TEXT_SIZE_STANDARD] = 1.0f, [SETUP_TEXT_SIZE_LARGE] = 1.25f, [SETUP_TEXT_SIZE_EXTRA_LARGE] = 1.5f,
};

void setup_answers_follow_language(setup_answers_t *answers) {
    const setup_language_t *language = &setup_languages[answers->language];
    snprintf(answers->keyboard_layout, sizeof(answers->keyboard_layout), "%s", language->keyboard_layout);
    snprintf(answers->time_zone, sizeof(answers->time_zone), "%s", language->time_zone);
}

void setup_answers_initialize(setup_answers_t *answers) {
    *answers = (setup_answers_t){ .language = 0, .text_size = SETUP_TEXT_SIZE_LARGE, .edition = SETUP_EDITION_PERSONAL };
    setup_answers_follow_language(answers);
}

float setup_answers_scale(const setup_answers_t *answers) {
    return text_scales[answers->text_size];
}

static int locale_format(const setup_answers_t *answers, char *buffer, size_t capacity) {
    return snprintf(buffer, capacity, "LANG=%s.UTF-8\n", setup_languages[answers->language].locale);
}

static int keyboard_format(const setup_answers_t *answers, char *buffer, size_t capacity) {
    return snprintf(buffer, capacity, "layout=%s\n", answers->keyboard_layout);
}

static int time_zone_format(const setup_answers_t *answers, char *buffer, size_t capacity) {
    return snprintf(buffer, capacity, "%s\n", answers->time_zone);
}

static int accessibility_format(const setup_answers_t *answers, char *buffer, size_t capacity) {
    return snprintf(buffer, capacity, "text_scale=%.2f\n", (double)setup_answers_scale(answers));
}

static int edition_format(const setup_answers_t *answers, char *buffer, size_t capacity) {
    return snprintf(buffer, capacity, "edition=%s\n", answers->edition == SETUP_EDITION_WORK ? "work" : "personal");
}

static const answer_file_t answer_files[] = {
    { "/etc/locale.conf", locale_format },
    { "/etc/ocarina/keyboard.conf", keyboard_format },
    { "/etc/timezone", time_zone_format },
    { "/etc/ocarina/accessibility.conf", accessibility_format },
    { "/etc/ocarina/edition.conf", edition_format },
};

static int write_all(int descriptor, const char *text, size_t length) {
    while (length > 0) {
        ssize_t written = write(descriptor, text, length);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return -1;
        text += written;
        length -= (size_t)written;
    }
    return 0;
}

/* Written beside the file and renamed over it, so a reader never sees half a file. */
static int file_replace(const char *path, const char *text, size_t length) {
    char new_path[FILE_CAPACITY];
    if (snprintf(new_path, sizeof(new_path), "%s%s", path, NEW_SUFFIX) >= (int)sizeof(new_path)) return -1;
    int descriptor = open(new_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, FILE_MODE);
    if (descriptor < 0) return -1;
    int failed = write_all(descriptor, text, length);
    if (close(descriptor) < 0) failed = -1;
    if (failed || rename(new_path, path) < 0) { unlink(new_path); return -1; }
    return 0;
}

int setup_answers_save(const setup_answers_t *answers) {
    int result = 0;
    for (size_t index = 0; index < sizeof(answer_files) / sizeof(answer_files[0]); index++) {
        const answer_file_t *file = &answer_files[index];
        char text[FILE_CAPACITY];
        int length = file->format(answers, text, sizeof(text));
        if (length < 0 || length >= (int)sizeof(text) || file_replace(file->path, text, (size_t)length) < 0) {
            fprintf(stderr, "[setup] cannot save %s: %s\n", file->path, strerror(errno));
            result = -1;
        }
    }
    if (result == 0) printf("[setup] answers saved\n");
    fflush(stdout);
    return result;
}
