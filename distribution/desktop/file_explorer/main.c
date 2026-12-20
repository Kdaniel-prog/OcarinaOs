/* distribution/desktop/file_explorer/main.c — ocarina-files [folder | file | computer: | trash:]: the window, the status bar and the shortcuts (docs/desktop/file-explorer.md). */
#include "file_explorer/file_explorer.h"
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define STATUS_TEXT_SIZE   12.8f
#define STATUS_PADDING     14.0f
#define EVENT_BUFFER_SIZE  4096

void explorer_status(explorer_t *explorer, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(explorer->status, sizeof(explorer->status), format, arguments);
    va_end(arguments);
}

/* "11 items   1 item selected · 84.2 MB   <the last action>". */
static void status_bar_draw(toolkit_canvas_t *canvas, explorer_t *explorer, const toolkit_rectangle_t *bar) {
    const listing_t *listing = &explorer->listing;
    char text[STATUS_CAPACITY * 2], size[24] = "";
    int selected = 0;
    uint64_t bytes = 0;
    for (int index = 0; index < listing->count; index++)
        if (listing->entries[index].selected) { selected++; bytes += listing->entries[index].is_directory ? 0 : (uint64_t)listing->entries[index].size; }
    if (bytes) size_text(bytes, size, sizeof(size));
    int length = snprintf(text, sizeof(text), "%d %s", listing->visible_count, listing->visible_count == 1 ? "item" : "items");
    if (selected && length < (int)sizeof(text))
        length += snprintf(text + length, sizeof(text) - (size_t)length, "     %d %s selected%s%s", selected, selected == 1 ? "item" : "items", size[0] ? " \u00b7 " : "", size);
    float y = bar->y + (bar->height - toolkit_text_line_height(canvas, STATUS_TEXT_SIZE)) / 2;
    toolkit_text_t counts = { text, bar->x + STATUS_PADDING, y, STATUS_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
    toolkit_draw_text(canvas, &counts);
    if (!explorer->status[0]) return;
    float x = counts.x + toolkit_text_width(canvas, &counts) + 2 * STATUS_PADDING;
    toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ explorer->status, x, y, STATUS_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY,
                                                         bar->x + bar->width - STATUS_PADDING - x });
}

static void explorer_draw(toolkit_canvas_t *canvas, void *context) {
    explorer_t *explorer = context;
    float width = toolkit_canvas_width(canvas), height = toolkit_canvas_height(canvas);
    toolkit_draw_box(canvas, &(toolkit_box_t){ { 0, 0, width, height }, 0, FRAME_FILL, NULL, 0, 0 });
    tabs_draw(canvas, explorer);
    toolbar_draw(canvas, explorer);
    float body = height - HEADER_HEIGHT - STATUS_BAR_HEIGHT, navigation = width < 640 ? 0 : NAVIGATION_WIDTH;
    if (navigation > 0) {
        navigation_pane_draw(canvas, explorer, &(toolkit_rectangle_t){ 0, HEADER_HEIGHT, navigation, body });
        toolkit_draw_box(canvas, &(toolkit_box_t){ { navigation, HEADER_HEIGHT, 1, body }, 0, TOOLKIT_COLOR_STROKE_SUBTLE, NULL, 0, 0 });
    }
    content_draw(canvas, explorer, &(toolkit_rectangle_t){ navigation + 1, HEADER_HEIGHT, width - navigation - 1, body });
    status_bar_draw(canvas, explorer, &(toolkit_rectangle_t){ 0, height - STATUS_BAR_HEIGHT, width, STATUS_BAR_HEIGHT });
    toolbar_menus_draw(canvas, explorer);
    content_menu_draw(canvas, explorer);
    dialogs_draw(canvas, explorer);
}

/* The address bar's typed path: "~" is the home folder; Enter goes there. */
static void address_go(explorer_t *explorer) {
    char path[LISTING_PATH_CAPACITY];
    const char *typed = explorer->address;
    if (typed[0] == '~') snprintf(path, sizeof(path), "%s%s", strcmp(explorer->user.home, "/") == 0 ? "" : explorer->user.home, typed + 1);
    else snprintf(path, sizeof(path), "%s", typed);
    size_t length = strlen(path);
    while (length > 1 && path[length - 1] == '/') path[--length] = 0;
    explorer->editing_address = 0;
    if (path[0]) explorer_navigate(explorer, path);
}

static int editing_key(explorer_t *explorer, const toolkit_key_t *key) {
    int enter = key->keysym == XKB_KEY_Return || key->keysym == XKB_KEY_KP_Enter, escape = key->keysym == XKB_KEY_Escape;
    if (explorer->renaming >= 0) {
        if (enter) operations_rename_finish(explorer);
        else if (escape) explorer->renaming = -1;
        return enter || escape;
    }
    if (explorer->editing_address) {
        if (enter) address_go(explorer);
        else if (escape) explorer->editing_address = 0;
        return enter || escape;
    }
    if (escape && explorer->listing.search[0]) {
        explorer->listing.search[0] = 0;
        listing_arrange(&explorer->listing);
        return 1;
    }
    return 0;
}

static int control_key(explorer_t *explorer, const toolkit_key_t *key) {
    int writable = operations_writable(explorer), folder = explorer->listing.kind == LOCATION_FOLDER;
    switch (key->keysym) {
    case XKB_KEY_a: content_select_all(explorer); return 1;
    case XKB_KEY_c: case XKB_KEY_x: if (folder && content_selected_count(explorer)) operations_clipboard_put(explorer, key->keysym == XKB_KEY_x); return 1;
    case XKB_KEY_v: if (writable) operations_paste(explorer); return 1;
    case XKB_KEY_N: case XKB_KEY_n: if (key->shift && writable) operations_create(explorer, 1); return key->shift;
    case XKB_KEY_l: explorer->editing_address = 1; snprintf(explorer->address, sizeof(explorer->address), "%s", explorer->listing.path); return 1;
    case XKB_KEY_f: case XKB_KEY_e: explorer->focus_search = 1; return 1;
    case XKB_KEY_r: explorer_refresh(explorer); return 1;
    case XKB_KEY_t: tabs_open(explorer, explorer->user.home); return 1;
    case XKB_KEY_w: tabs_close(explorer, explorer->active_tab); return 1;
    case XKB_KEY_Tab: tabs_select(explorer, (explorer->active_tab + 1) % explorer->tab_count); return 1;
    default: return 0;
    }
}

static void delete_requested(explorer_t *explorer, int for_good) {
    if (!content_selected_count(explorer) || explorer->listing.kind == LOCATION_COMPUTER) return;
    if (for_good || explorer->listing.kind == LOCATION_TRASH) explorer->dialog = DIALOG_DELETE_FOR_GOOD;
    else operations_trash_selected(explorer);
}

static int explorer_key(const toolkit_key_t *key, void *context) {
    explorer_t *explorer = context;
    if (dialogs_key(explorer, key) || toolkit_menu_key(&explorer->menu, key) || editing_key(explorer, key)) return 1;
    if (toolkit_window_typing(explorer->window)) return 0;   /* Ctrl+C, Delete and the arrows belong to the field */
    if (key->alt) {
        if (key->keysym == XKB_KEY_Left) explorer_back(explorer);
        else if (key->keysym == XKB_KEY_Right) explorer_forward(explorer);
        else if (key->keysym == XKB_KEY_Up) explorer_up(explorer);
        else if ((key->keysym == XKB_KEY_Return || key->keysym == XKB_KEY_KP_Enter) && content_selected_count(explorer) == 1 && explorer->cursor >= 0) {
            explorer->dialog = DIALOG_PROPERTIES;
            explorer->dialog_entry = explorer->listing.visible[explorer->cursor];
        } else return 0;
        return 1;
    }
    if (key->control) return control_key(explorer, key);
    switch (key->keysym) {
    case XKB_KEY_BackSpace: explorer_back(explorer); return 1;
    case XKB_KEY_F5: explorer_refresh(explorer); return 1;
    case XKB_KEY_F2: operations_rename_begin(explorer); return 1;
    case XKB_KEY_Delete: delete_requested(explorer, key->shift); return 1;
    case XKB_KEY_Escape:
        for (int index = 0; index < explorer->listing.count; index++) explorer->listing.entries[index].selected = 0;
        return 1;
    default: return content_key(explorer, key);
    }
}

static int folder_changed(int descriptor, void *context) {
    char buffer[EVENT_BUFFER_SIZE] __attribute__((aligned(__alignof__(struct inotify_event))));
    while (read(descriptor, buffer, sizeof(buffer)) > 0) {}
    explorer_t *explorer = context;
    if (explorer->renaming < 0) explorer_refresh(explorer);
    return 1;
}

/* A file argument (a recent file from Start) opens its folder with the file selected. */
static void start_location(explorer_t *explorer, const char *argument) {
    struct stat status;
    if (!argument) { tabs_open(explorer, explorer->user.home); return; }
    if (argument[0] != '/' || stat(argument, &status) < 0 || S_ISDIR(status.st_mode)) { tabs_open(explorer, argument); return; }
    char folder[LISTING_PATH_CAPACITY];
    snprintf(folder, sizeof(folder), "%s", argument);
    char *slash = strrchr(folder, '/');
    if (slash == folder) folder[1] = 0;
    else *slash = 0;
    tabs_open(explorer, folder);
    for (int index = 0; index < explorer->listing.visible_count; index++) {
        listing_entry_t *entry = &explorer->listing.entries[explorer->listing.visible[index]];
        if (strcmp(entry->name, strrchr(argument, '/') + 1) != 0) continue;
        entry->selected = 1;
        explorer->cursor = explorer->anchor = index;
    }
}

int main(int argc, char **argv) {
    static explorer_t explorer = { .cursor = -1, .anchor = -1, .renaming = -1, .operation = -1, .watch = -1, .watched = -1 };
    signal(SIGCHLD, SIG_IGN);              /* started programs and paste helpers are never waited for */
    session_user_read(&explorer.user);
    clock_format_read(&explorer.clock);
    explorer.listing.home = explorer.drives.home = explorer.user.home;
    explorer.window = toolkit_window_create(&(toolkit_window_options_t){
        .title = "File Explorer", .handlers = { explorer_draw, explorer_key, &explorer }, .app_id = "ocarina-files" });
    if (!explorer.window) {
        fprintf(stderr, "[files] no Wayland compositor\n");
        return 1;
    }
    toolkit_window_follow_accessibility(explorer.window);
    explorer.watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (explorer.watch >= 0 && toolkit_window_add_source(explorer.window, &(toolkit_source_t){ explorer.watch, folder_changed, &explorer }) < 0) {
        close(explorer.watch);
        explorer.watch = -1;
    }
    start_location(&explorer, argc > 1 ? argv[1] : NULL);
    printf("[files] showing %s\n", explorer.listing.path);
    fflush(stdout);
    int result = toolkit_window_run(explorer.window);
    listing_free(&explorer.listing);
    listing_free(&explorer.drives);
    return result;
}
