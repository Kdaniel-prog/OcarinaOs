/* distribution/desktop/setup_wizard/answers.c — the wizard's answers and the key=value files the installed system reads (docs/desktop/setup-wizard.md#answers). */
#include "setup_wizard.h"
#include "account/account.h"
#include "apps/apps.h"
#include "clock/clock_settings.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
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
    setup_clock_follow_language(answers);
}

void setup_answers_initialize(setup_answers_t *answers) {
    *answers = (setup_answers_t){ .language = 0, .text_size = SETUP_TEXT_SIZE_LARGE, .edition = SETUP_EDITION_PERSONAL,
                                  .accessibility = { 1, SETUP_VOICE_CALM, 1.0f, 0, 0 },
                                  .privacy = { SETUP_PERMISSION_ASK, SETUP_PERMISSION_ASK, 0, 1, 0 },
                                  .apps = setup_apps_recommended(),
                                  .clock_automatic = 1, .time_zone_automatic = 1 };
    setup_answers_follow_language(answers);
}

float setup_answers_scale(const setup_answers_t *answers) {
    return text_scales[answers->text_size];
}

static int locale_format(const setup_answers_t *answers, char *buffer, size_t capacity) {
    return snprintf(buffer, capacity, "LANG=%s.UTF-8\n", setup_languages[answers->language].locale);
}

/* A layout table name "us-intl" is the XKB layout "us" with the variant "intl". */
static void layout_split(const char *name, char layout[SETUP_KEYBOARD_LAYOUT_CAPACITY], char variant[SETUP_KEYBOARD_LAYOUT_CAPACITY]) {
    int length = (int)strcspn(name, "-");
    snprintf(layout, SETUP_KEYBOARD_LAYOUT_CAPACITY, "%.*s", length, name);
    snprintf(variant, SETUP_KEYBOARD_LAYOUT_CAPACITY, "%s", name[length] ? name + length + 1 : "");
}

/* "layout=hu,us" and "variant=,intl": comma lists the compositor reads (docs/desktop/compositor.md#keyboard-layouts). */
static int keyboard_format(const setup_answers_t *answers, char *buffer, size_t capacity) {
    char layout[2][SETUP_KEYBOARD_LAYOUT_CAPACITY], variant[2][SETUP_KEYBOARD_LAYOUT_CAPACITY];
    layout_split(answers->keyboard_layout, layout[0], variant[0]);
    if (!answers->keyboard_second_layout[0]) return snprintf(buffer, capacity, "layout=%s\nvariant=%s\n", layout[0], variant[0]);
    layout_split(answers->keyboard_second_layout, layout[1], variant[1]);
    return snprintf(buffer, capacity, "layout=%s,%s\nvariant=%s,%s\n", layout[0], layout[1], variant[0], variant[1]);
}

static const char *yes_no(int value) {
    return value ? "yes" : "no";
}

static int accessibility_format(const setup_answers_t *answers, char *buffer, size_t capacity) {
    const setup_accessibility_t *accessibility = &answers->accessibility;
    return snprintf(buffer, capacity, "text_scale=%.2f\nread_aloud=%s\nvoice=%s\nspeech_speed=%.1f\nhigh_contrast=%s\nreduce_motion=%s\n",
                    (double)setup_answers_scale(answers), yes_no(accessibility->read_aloud), setup_voices[accessibility->voice].variant,
                    (double)accessibility->speed, yes_no(accessibility->high_contrast), yes_no(accessibility->reduce_motion));
}

static int edition_format(const setup_answers_t *answers, char *buffer, size_t capacity) {
    return snprintf(buffer, capacity, "edition=%s\n", answers->edition == SETUP_EDITION_WORK ? "work" : "personal");
}

static const char *const permission_names[] = { [SETUP_PERMISSION_ASK] = "ask", [SETUP_PERMISSION_ALLOW] = "allow", [SETUP_PERMISSION_NEVER] = "never" };

/* The defaults for every app that the permissions panel (roadmap U7) starts from; keys in docs/desktop/setup-wizard.md#privacy. */
static int privacy_format(const setup_answers_t *answers, char *buffer, size_t capacity) {
    const setup_privacy_t *privacy = &answers->privacy;
    return snprintf(buffer, capacity, "camera=%s\nmicrophone=%s\nlocation=%s\nfiles=%s\nerror_reports=%s\n", permission_names[privacy->camera],
                    permission_names[privacy->microphone], privacy->location ? "ask" : "never", privacy->ask_before_files ? "ask" : "allow",
                    yes_no(privacy->error_reports));
}

/* One line per app of the catalogue, "chrome=yes", for the first-start app installer (U2). */
static int apps_format(const setup_answers_t *answers, char *buffer, size_t capacity) {
    size_t length = 0;
    for (int index = 0; index < setup_app_count; index++) {
        int written = snprintf(buffer + length, capacity - length, "%s=%s\n", setup_apps[index].identifier,
                               (answers->apps >> index) & 1u ? "yes" : "no");
        if (written < 0 || (size_t)written >= capacity - length) return -1;
        length += (size_t)written;
    }
    return (int)length;
}

static const answer_file_t answer_files[] = {
    { "/etc/locale.conf", locale_format },
    { "/etc/ocarina/keyboard.conf", keyboard_format },
    { "/etc/ocarina/clock.conf", setup_clock_settings_format },
    { "/etc/ocarina/accessibility.conf", accessibility_format },
    { "/etc/ocarina/edition.conf", edition_format },
    { "/etc/ocarina/privacy.conf", privacy_format },
    { "/etc/ocarina/apps.conf", apps_format },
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

/* The mode is set before the text is written, so a secret is never readable by others, even briefly. */
int setup_file_replace(const char *path, const char *text, size_t length, unsigned mode) {
    char new_path[FILE_CAPACITY];
    if (snprintf(new_path, sizeof(new_path), "%s%s", path, NEW_SUFFIX) >= (int)sizeof(new_path)) return -1;
    int descriptor = open(new_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (descriptor < 0) return -1;
    int failed = fchmod(descriptor, mode) < 0 || write_all(descriptor, text, length) < 0;
    if (close(descriptor) < 0) failed = 1;
    if (failed || rename(new_path, path) < 0) { unlink(new_path); return -1; }
    return 0;
}

int setup_answers_save(const setup_answers_t *answers) {
    int result = 0;
    for (size_t index = 0; index < sizeof(answer_files) / sizeof(answer_files[0]); index++) {
        const answer_file_t *file = &answer_files[index];
        char text[FILE_CAPACITY];
        int length = file->format(answers, text, sizeof(text));
        if (length < 0 || length >= (int)sizeof(text) || setup_file_replace(file->path, text, (size_t)length, FILE_MODE) < 0) {
            fprintf(stderr, "[setup] cannot save %s: %s\n", file->path, strerror(errno));
            result = -1;
        }
    }
    if (setup_account_save(&answers->account) < 0) result = -1;
    if (setup_time_zone_save(answers) < 0) {
        fprintf(stderr, "[setup] cannot save the time zone %s: %s\n", answers->time_zone, strerror(errno));
        result = -1;
    }
    if (result == 0) printf("[setup] answers saved\n");
    fflush(stdout);
    return result;
}
