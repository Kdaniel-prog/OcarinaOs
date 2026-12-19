/* distribution/desktop/shell/applications/applications.c — desktop entries (freedesktop Desktop Entry Specification) and program start. */
#include "applications.h"
#include "settings_file/settings_file.h"
#include <dirent.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define LINE_CAPACITY      512
#define ARGUMENT_LIMIT     8
#define PATH_CAPACITY      320
#define GENERIC_ICON       "ic_fluent_apps_24_regular"
#define FLUENT_PREFIX      "ic_fluent_"

static void value_copy(char *destination, size_t capacity, const char *value) {
    snprintf(destination, capacity, "%s", value);
}

/* Exec= field codes (%f, %U, ...) stand for files and URLs the shell does not pass; "%%" is a percent sign. */
static void command_copy(char *destination, size_t capacity, const char *value) {
    size_t length = 0;
    for (const char *cursor = value; *cursor && length + 1 < capacity; cursor++) {
        if (cursor[0] == '%' && cursor[1]) { if (cursor[1] == '%') destination[length++] = '%'; cursor++; continue; }
        destination[length++] = *cursor;
    }
    while (length > 0 && destination[length - 1] == ' ') length--;
    destination[length] = 0;
}

/* Fills the entry from the [Desktop Entry] group; returns 1 when it is a program to show. */
static int entry_read(FILE *file, application_t *application) {
    char line[LINE_CAPACITY];
    int in_group = 0, shown = 1, is_application = 0;
    while (fgets(line, sizeof(line), file)) {
        line[strcspn(line, "\r\n")] = 0;
        if (line[0] == '[') { in_group = strcmp(line, "[Desktop Entry]") == 0; continue; }
        if (!in_group) continue;
        char *equals = strchr(line, '=');
        if (!equals) continue;
        *equals = 0;
        const char *key = line, *value = equals + 1;
        if (strcmp(key, "Name") == 0) value_copy(application->name, sizeof(application->name), value);
        else if (strcmp(key, "Exec") == 0) command_copy(application->command, sizeof(application->command), value);
        else if (strcmp(key, "Icon") == 0) value_copy(application->icon, sizeof(application->icon), value);
        else if (strcmp(key, "Keywords") == 0) value_copy(application->keywords, sizeof(application->keywords), value);
        else if (strcmp(key, "Type") == 0) is_application = strcmp(value, "Application") == 0;
        else if ((strcmp(key, "NoDisplay") == 0 || strcmp(key, "Hidden") == 0) && strcmp(value, "true") == 0) shown = 0;
    }
    return shown && is_application && application->name[0] && application->command[0];
}

static int name_order(const void *first, const void *second) {
    return strcasecmp(((const application_t *)first)->name, ((const application_t *)second)->name);
}

static int id_order(const void *first, const void *second) {
    return strcmp((*(const application_t *const *)first)->id, (*(const application_t *const *)second)->id);
}

static int entry_add(application_list_t *list, int *capacity, const char *directory, const char *file_name) {
    size_t length = strlen(file_name);
    if (length <= 8 || strcmp(file_name + length - 8, ".desktop") != 0 || length - 8 >= APPLICATION_ID_CAPACITY) return 0;
    if (list->count == *capacity) {
        int grown = *capacity ? *capacity * 2 : 16;
        application_t *entries = realloc(list->entries, sizeof(*entries) * (size_t)grown);
        if (!entries) return -1;
        list->entries = entries;
        *capacity = grown;
    }
    char path[PATH_CAPACITY];
    snprintf(path, sizeof(path), "%s/%s", directory, file_name);
    FILE *file = fopen(path, "re");
    if (!file) return 0;
    application_t *application = &list->entries[list->count];
    *application = (application_t){ .icon = GENERIC_ICON };
    memcpy(application->id, file_name, length - 8);
    if (entry_read(file, application)) list->count++;
    fclose(file);
    return 0;
}

int applications_load(application_list_t *list) {
    *list = (application_list_t){ 0 };
    int capacity = 0;
    DIR *directory = opendir(APPLICATIONS_DIRECTORY);
    if (directory) {
        struct dirent *entry;
        while ((entry = readdir(directory)))
            if (entry_add(list, &capacity, APPLICATIONS_DIRECTORY, entry->d_name) < 0) { closedir(directory); applications_free(list); return -1; }
        closedir(directory);
    }
    qsort(list->entries, (size_t)list->count, sizeof(*list->entries), name_order);
    list->by_id = malloc(sizeof(*list->by_id) * (size_t)(list->count ? list->count : 1));
    if (!list->by_id) { applications_free(list); return -1; }
    for (int index = 0; index < list->count; index++) list->by_id[index] = &list->entries[index];
    qsort(list->by_id, (size_t)list->count, sizeof(*list->by_id), id_order);
    return 0;
}

void applications_free(application_list_t *list) {
    free(list->entries);
    free(list->by_id);
    *list = (application_list_t){ 0 };
}

const application_t *applications_find(const application_list_t *list, const char *id) {
    application_t key = { 0 };
    value_copy(key.id, sizeof(key.id), id);
    const application_t *pointer = &key;
    const application_t **found = list->count ? bsearch(&pointer, list->by_id, (size_t)list->count, sizeof(*list->by_id), id_order) : NULL;
    return found ? *found : NULL;
}

int application_matches(const application_t *application, const char *query) {
    return !query[0] || strcasestr(application->name, query) || strcasestr(application->keywords, query);
}

int applications_pinned_read(const application_list_t *list, const char *key, const char *defaults, char (*ids)[APPLICATION_ID_CAPACITY], int limit) {
    char value[LINE_CAPACITY];
    if (settings_file_get(SHELL_SETTINGS_FILE, key, value, sizeof(value)) < 0) snprintf(value, sizeof(value), "%s", defaults);
    int count = 0;
    for (char *cursor = value, *word; count < limit && (word = strsep(&cursor, " ")); )
        if (word[0] && applications_find(list, word)) snprintf(ids[count++], APPLICATION_ID_CAPACITY, "%s", word);
    return count;
}

int applications_pinned_index(char (*ids)[APPLICATION_ID_CAPACITY], int count, const char *id) {
    for (int index = 0; index < count; index++)
        if (strcmp(ids[index], id) == 0) return index;
    return -1;
}

int applications_pin_toggle(char (*ids)[APPLICATION_ID_CAPACITY], int *count, int limit, const char *id) {
    int index = applications_pinned_index(ids, *count, id);
    if (index >= 0) {
        memmove(ids[index], ids[index + 1], (size_t)(*count - index - 1) * sizeof(ids[0]));
        (*count)--;
        return 0;
    }
    if (*count >= limit) return 0;
    snprintf(ids[(*count)++], APPLICATION_ID_CAPACITY, "%s", id);
    return 1;
}

int applications_pinned_write(const char *key, char (*ids)[APPLICATION_ID_CAPACITY], int count) {
    char value[LINE_CAPACITY] = "";
    size_t length = 0;
    for (int index = 0; index < count; index++) {
        int written = snprintf(value + length, sizeof(value) - length, "%s%s", index ? " " : "", ids[index]);
        if (written < 0 || (size_t)written >= sizeof(value) - length) return -1;
        length += (size_t)written;
    }
    return settings_file_set(SHELL_SETTINGS_FILE, key, value);
}

int application_launch(const application_t *application, const char *argument) {
    char command[APPLICATION_COMMAND_CAPACITY];
    value_copy(command, sizeof(command), application->command);
    char *arguments[ARGUMENT_LIMIT + 2];
    int count = 0;
    for (char *cursor = command, *word; count < ARGUMENT_LIMIT && (word = strsep(&cursor, " ")); )
        if (word[0]) arguments[count++] = word;
    if (argument) arguments[count++] = (char *)argument;
    arguments[count] = NULL;
    if (count == 0) return -1;
    pid_t child = fork();
    if (child < 0) return -1;
    if (child == 0) {
        signal(SIGCHLD, SIG_DFL);   /* the shell ignores it so its children need no reaping; the program must not inherit that */
        setsid();
        execvp(arguments[0], arguments);
        _exit(127);
    }
    printf("[shell] started %s\n", application->id);
    fflush(stdout);
    return 0;
}

int applications_launch_id(const application_list_t *list, const char *id, const char *argument) {
    const application_t *application = applications_find(list, id);
    return application ? application_launch(application, argument) : -1;
}

void application_icon_draw(toolkit_canvas_t *canvas, const application_t *application, const toolkit_rectangle_t *area) {
    const char *icon = application && strncmp(application->icon, FLUENT_PREFIX, sizeof(FLUENT_PREFIX) - 1) == 0 ? application->icon : GENERIC_ICON;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ icon, *area, TOOLKIT_COLOR_TEXT_PRIMARY });
}
