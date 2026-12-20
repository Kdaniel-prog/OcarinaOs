/* distribution/desktop/shell/desktop_icons/main.c — ocarina-desktop: the wallpaper and the desktop icons on the background layer (docs/desktop/shell.md#desktop). */
#include "applications/applications.h"
#include "file_operations/file_operations.h"
#include "file_types/file_types.h"
#include "session/session.h"
#include "taskbar/taskbar.h"
#include "trash/trash.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define ICON_LIMIT          128
#define NAME_CAPACITY       256
#define GRID_MARGIN         8.0f
#define TILE_WIDTH          84.0f
#define TILE_HEIGHT         90.0f
#define TILE_GAP            4.0f
#define TILE_RADIUS         4.0f
#define TILE_ICON_SIZE      44.0f
#define TILE_ICON_TOP       8.0f
#define LABEL_TEXT_SIZE     13.0f
#define LABEL_SIDE          4.0f
#define LABEL_GAP           6.0f
#define LABEL_SHADOW        0x99000000u
#define SELECTED_FILL       0x334CC2FFu
#define SELECTED_STROKE     0x664CC2FFu
#define HOVER_FILL          0x14FFFFFFu
#define ICON_GROUP          1
#define EVENT_BUFFER_SIZE   4096

typedef enum {
    ICON_THIS_PC,
    ICON_TRASH,
    ICON_FILE,                             /* a file or folder in ~/Desktop */
} icon_kind_t;

typedef struct {
    icon_kind_t kind;
    char        name[NAME_CAPACITY];
    int         is_directory;
} desktop_icon_t;

typedef enum {
    MENU_FOR_DESKTOP,
    MENU_FOR_FILE,
    MENU_FOR_TRASH,
    MENU_FOR_THIS_PC,
} menu_target_t;

typedef struct {
    toolkit_window_t     *window;
    application_list_t    applications;
    session_user_t        user;
    char                  folder[SESSION_PATH_CAPACITY];   /* ~/Desktop */
    desktop_icon_t        icons[ICON_LIMIT];
    int                   count;
    int                   selected;        /* -1: none */
    int                   trash_full;
    toolkit_menu_state_t  menu;
    menu_target_t         menu_target;
    int                   renaming;        /* the icon whose name is being edited, -1: none */
    char                  new_name[NAME_CAPACITY];
} desktop_t;

/* ── The icons ─────────────────────────────────────────────────────────── */

static int icon_compare(const void *left, const void *right) {
    const desktop_icon_t *a = left, *b = right;
    if (a->is_directory != b->is_directory) return b->is_directory - a->is_directory;
    return strcasecmp(a->name, b->name);
}

/* This PC and the Recycle Bin, then the Desktop folder with folders first, by name. */
static void icons_scan(desktop_t *desktop) {
    desktop->icons[0] = (desktop_icon_t){ ICON_THIS_PC, "This PC", 1 };
    desktop->icons[1] = (desktop_icon_t){ ICON_TRASH, "Recycle Bin", 1 };
    desktop->count = 2;
    desktop->trash_full = trash_has_items(desktop->user.home);
    DIR *folder = opendir(desktop->folder);
    if (folder) {
        struct dirent *entry;
        while (desktop->count < ICON_LIMIT && (entry = readdir(folder))) {
            if (entry->d_name[0] == '.' || strlen(entry->d_name) >= NAME_CAPACITY) continue;
            desktop_icon_t *icon = &desktop->icons[desktop->count++];
            *icon = (desktop_icon_t){ .kind = ICON_FILE };
            snprintf(icon->name, sizeof(icon->name), "%s", entry->d_name);
            char path[FILE_PATH_CAPACITY];
            struct stat status;
            snprintf(path, sizeof(path), "%s/%s", desktop->folder, entry->d_name);
            icon->is_directory = stat(path, &status) == 0 && S_ISDIR(status.st_mode);
        }
        closedir(folder);
    }
    qsort(desktop->icons + 2, (size_t)(desktop->count - 2), sizeof(desktop->icons[0]), icon_compare);
    if (desktop->selected >= desktop->count) desktop->selected = -1;
}

static int icon_find(const desktop_t *desktop, const char *name) {
    for (int index = 2; index < desktop->count; index++)
        if (strcmp(desktop->icons[index].name, name) == 0) return index;
    return -1;
}

static void icon_path(const desktop_t *desktop, const desktop_icon_t *icon, char *path, size_t capacity) {
    snprintf(path, capacity, "%s/%s", desktop->folder, icon->name);
}

static void icon_open(desktop_t *desktop, const desktop_icon_t *icon) {
    char path[FILE_PATH_CAPACITY];
    if (icon->kind == ICON_THIS_PC) snprintf(path, sizeof(path), "computer:");
    else if (icon->kind == ICON_TRASH) snprintf(path, sizeof(path), "trash:");
    else icon_path(desktop, icon, path, sizeof(path));
    applications_launch_id(&desktop->applications, "ocarina-files", path);
}

static void icon_trash(desktop_t *desktop, int index) {
    char path[FILE_PATH_CAPACITY];
    icon_path(desktop, &desktop->icons[index], path, sizeof(path));
    if (trash_move(desktop->user.home, path) < 0) fprintf(stderr, "[shell] desktop: cannot move %s to the Recycle Bin: %s\n", path, strerror(errno));
    desktop->selected = -1;
    icons_scan(desktop);
}

static void rename_begin(desktop_t *desktop, int index) {
    desktop->renaming = index;
    desktop->selected = index;
    snprintf(desktop->new_name, sizeof(desktop->new_name), "%s", desktop->icons[index].name);
}

static void rename_finish(desktop_t *desktop) {
    const desktop_icon_t *icon = &desktop->icons[desktop->renaming];
    desktop->renaming = -1;
    if (!desktop->new_name[0] || strchr(desktop->new_name, '/') || strcmp(desktop->new_name, icon->name) == 0) return;
    char from[FILE_PATH_CAPACITY], to[FILE_PATH_CAPACITY];
    icon_path(desktop, icon, from, sizeof(from));
    snprintf(to, sizeof(to), "%s/%s", desktop->folder, desktop->new_name);
    if (access(to, F_OK) == 0 || rename(from, to) < 0) { fprintf(stderr, "[shell] desktop: cannot rename %s\n", from); return; }
    char name[NAME_CAPACITY];
    snprintf(name, sizeof(name), "%s", desktop->new_name);
    icons_scan(desktop);
    desktop->selected = icon_find(desktop, name);
}

/* "New folder" or "New text document.txt", then its name is ready for typing. */
static void item_create(desktop_t *desktop, int is_folder) {
    char path[FILE_PATH_CAPACITY];
    if (mkdir(desktop->folder, 0755) < 0 && errno != EEXIST) return;
    if (file_free_name(desktop->folder, is_folder ? "New folder" : "New text document.txt", path, sizeof(path)) < 0) return;
    if (is_folder ? mkdir(path, 0755) : close(open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644))) return;
    icons_scan(desktop);
    int index = icon_find(desktop, strrchr(path, '/') + 1);
    if (index >= 0) rename_begin(desktop, index);
}

/* ── Watching ~/Desktop and the Trash ──────────────────────────────────── */

static int folders_changed(int descriptor, void *context) {
    char buffer[EVENT_BUFFER_SIZE] __attribute__((aligned(__alignof__(struct inotify_event))));
    while (read(descriptor, buffer, sizeof(buffer)) > 0) {}
    desktop_t *desktop = context;
    if (desktop->renaming < 0) icons_scan(desktop);
    return 1;
}

static void folders_watch(desktop_t *desktop) {
    char trash_path[FILE_PATH_CAPACITY];
    int watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (watch < 0) return;
    uint32_t events = IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO;
    inotify_add_watch(watch, desktop->folder, events);
    if (trash_files_folder(desktop->user.home, trash_path, sizeof(trash_path)) == 0) inotify_add_watch(watch, trash_path, events);
    if (toolkit_window_add_source(desktop->window, &(toolkit_source_t){ watch, folders_changed, desktop }) < 0) close(watch);
}

/* ── Drawing ───────────────────────────────────────────────────────────── */

static const char *icon_glyph(const desktop_t *desktop, const desktop_icon_t *icon) {
    if (icon->kind == ICON_THIS_PC) return "ic_fluent_laptop_48_color";
    if (icon->kind == ICON_TRASH) return desktop->trash_full ? "ic_fluent_bin_recycle_full_24_regular" : "ic_fluent_bin_recycle_24_regular";
    return file_type_of(icon->name, icon->is_directory).icon;
}

static void label_draw(toolkit_canvas_t *canvas, desktop_t *desktop, int index, const toolkit_rectangle_t *tile) {
    float y = tile->y + TILE_ICON_TOP + TILE_ICON_SIZE + LABEL_GAP, width = tile->width - 2 * LABEL_SIDE;
    if (index == desktop->renaming) {
        float height = toolkit_text_line_height(canvas, LABEL_TEXT_SIZE) + 8;
        toolkit_focus_next(canvas);
        toolkit_next(canvas, &(toolkit_next_t){ .name = "New name" });
        toolkit_text_field(canvas, &(toolkit_text_field_t){ { tile->x - TILE_GAP, y - 4, tile->width + 2 * TILE_GAP, height }, desktop->new_name,
                                                            sizeof(desktop->new_name), NULL, NULL, LABEL_TEXT_SIZE });
        return;
    }
    toolkit_text_t label = { desktop->icons[index].name, 0, y, LABEL_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, LABEL_SHADOW, width };
    toolkit_text_t measured = label;
    measured.maximum_width = 0;
    float text_width = toolkit_text_width(canvas, &measured);
    label.x = tile->x + LABEL_SIDE + (text_width < width ? (width - text_width) / 2 : 0);
    label.x += 1; label.y += 1;
    toolkit_draw_text_fitted(canvas, &label);
    label.x -= 1; label.y -= 1;
    label.color = TOOLKIT_COLOR_TEXT_PRIMARY;
    toolkit_draw_text_fitted(canvas, &label);
}

static void icon_draw(toolkit_canvas_t *canvas, desktop_t *desktop, int index, const toolkit_rectangle_t *tile) {
    const desktop_icon_t *icon = &desktop->icons[index];
    int selected = index == desktop->selected;
    toolkit_next(canvas, &(toolkit_next_t){ icon->name, 0, TOOLKIT_ROLE_LIST_ITEM });
    uint32_t flags = TOOLKIT_REGION_FOCUSABLE | TOOLKIT_REGION_MENU_ITEM | (selected ? TOOLKIT_REGION_CHECKED : 0);
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ *tile, flags, NULL, ICON_GROUP });
    if (selected) toolkit_draw_box(canvas, &(toolkit_box_t){ *tile, TILE_RADIUS, SELECTED_FILL, NULL, SELECTED_STROKE, 1 });
    else if (state & TOOLKIT_HOVERED) toolkit_draw_box(canvas, &(toolkit_box_t){ *tile, TILE_RADIUS, HOVER_FILL, NULL, 0, 0 });
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ icon_glyph(desktop, icon), { tile->x + (tile->width - TILE_ICON_SIZE) / 2, tile->y + TILE_ICON_TOP, TILE_ICON_SIZE,
                                                                             TILE_ICON_SIZE }, TOOLKIT_COLOR_TEXT_PRIMARY });
    label_draw(canvas, desktop, index, tile);
    if (state & TOOLKIT_FOCUSED) {
        toolkit_draw_focus_ring(canvas, tile, TILE_RADIUS);
        desktop->selected = index;
    }
    if ((state & TOOLKIT_ACTIVATED) && desktop->renaming != index) {
        int open = (state & TOOLKIT_DOUBLE) || ((state & TOOLKIT_FOCUSED) && selected);
        desktop->selected = index;
        if (desktop->renaming >= 0) rename_finish(desktop);
        if (open) icon_open(desktop, icon);
    }
    if (state & TOOLKIT_SECONDARY) {
        float x, y;
        toolkit_pointer_position(canvas, &x, &y);
        desktop->selected = index;
        desktop->menu_target = icon->kind == ICON_THIS_PC ? MENU_FOR_THIS_PC : icon->kind == ICON_TRASH ? MENU_FOR_TRASH : MENU_FOR_FILE;
        toolkit_menu_open(&desktop->menu, x >= 0 ? x : tile->x + tile->width, y >= 0 ? y : tile->y);
    }
}

static const toolkit_menu_item_t desktop_menu[] = {
    { "ic_fluent_folder_add_20_regular", "New folder", NULL, 0, 0 },
    { "ic_fluent_document_add_20_regular", "New text document", NULL, 0, 0 },
    { "ic_fluent_arrow_clockwise_20_regular", "Refresh", "F5", 1, 0 },
    { "ic_fluent_folder_open_20_regular", "Open in File Explorer", NULL, 0, 0 },
    { "ic_fluent_desktop_20_regular", "Display settings", NULL, 1, 0 },
};
static const toolkit_menu_item_t file_menu[] = {
    { "ic_fluent_open_20_regular", "Open", "Enter", 0, 0 },
    { "ic_fluent_rename_20_regular", "Rename", "F2", 1, 0 },
    { "ic_fluent_bin_recycle_20_regular", "Move to Recycle Bin", "Del", 0, 0 },
};
static const toolkit_menu_item_t trash_menu[] = {
    { "ic_fluent_open_20_regular", "Open", "Enter", 0, 0 },
    { "ic_fluent_delete_20_regular", "Empty Recycle Bin", NULL, 1, 0 },
};
static const toolkit_menu_item_t this_pc_menu[] = {
    { "ic_fluent_open_20_regular", "Open", "Enter", 0, 0 },
    { "ic_fluent_info_20_regular", "About this PC", NULL, 1, 0 },
};

#define MENU(items) { &desktop->menu, items, (int)(sizeof(items) / sizeof(items[0])) }

static void menu_draw(toolkit_canvas_t *canvas, desktop_t *desktop) {
    if (desktop->menu_target == MENU_FOR_DESKTOP) {
        int chosen = toolkit_menu(canvas, &(toolkit_menu_t)MENU(desktop_menu));
        if (chosen == 0 || chosen == 1) item_create(desktop, chosen == 0);
        else if (chosen == 2) icons_scan(desktop);
        else if (chosen == 3) applications_launch_id(&desktop->applications, "ocarina-files", desktop->folder);
        else if (chosen == 4) applications_launch_id(&desktop->applications, "ocarina-settings", "display");
        return;
    }
    if (desktop->selected < 0) { desktop->menu.open = 0; return; }
    const desktop_icon_t *icon = &desktop->icons[desktop->selected];
    if (desktop->menu_target == MENU_FOR_FILE) {
        int chosen = toolkit_menu(canvas, &(toolkit_menu_t)MENU(file_menu));
        if (chosen == 0) icon_open(desktop, icon);
        else if (chosen == 1) rename_begin(desktop, desktop->selected);
        else if (chosen == 2) icon_trash(desktop, desktop->selected);
    } else if (desktop->menu_target == MENU_FOR_TRASH) {
        int chosen = toolkit_menu(canvas, &(toolkit_menu_t)MENU(trash_menu));
        if (chosen == 0) icon_open(desktop, icon);
        else if (chosen == 1) { trash_delete(desktop->user.home, NULL); icons_scan(desktop); }
    } else {
        int chosen = toolkit_menu(canvas, &(toolkit_menu_t)MENU(this_pc_menu));
        if (chosen == 0) icon_open(desktop, icon);
        else if (chosen == 1) applications_launch_id(&desktop->applications, "ocarina-settings", "about");
    }
}

static void desktop_draw(toolkit_canvas_t *canvas, void *context) {
    desktop_t *desktop = context;
    float width = toolkit_canvas_width(canvas), height = toolkit_canvas_height(canvas);
    toolkit_rectangle_t screen = { 0, 0, width, height };
    toolkit_draw_wallpaper(canvas, &screen);
    uint32_t background = toolkit_region(canvas, &(toolkit_region_t){ screen, 0, NULL, 0 });
    if (background & TOOLKIT_ACTIVATED) {
        if (desktop->renaming >= 0) rename_finish(desktop);
        desktop->selected = -1;
    }
    if (background & TOOLKIT_SECONDARY) {
        float x, y;
        toolkit_pointer_position(canvas, &x, &y);
        desktop->selected = -1;
        desktop->menu_target = MENU_FOR_DESKTOP;
        toolkit_menu_open(&desktop->menu, x, y);
    }
    int rows = (int)((height - TASKBAR_HEIGHT - 2 * GRID_MARGIN + TILE_GAP) / (TILE_HEIGHT + TILE_GAP));
    if (rows < 1) rows = 1;
    for (int index = 0; index < desktop->count; index++) {
        toolkit_rectangle_t tile = { GRID_MARGIN + (float)(index / rows) * (TILE_WIDTH + TILE_GAP), GRID_MARGIN + (float)(index % rows) * (TILE_HEIGHT + TILE_GAP),
                                     TILE_WIDTH, TILE_HEIGHT };
        if (tile.x + tile.width > width) break;
        icon_draw(canvas, desktop, index, &tile);
    }
    menu_draw(canvas, desktop);
}

static int desktop_key(const toolkit_key_t *key, void *context) {
    desktop_t *desktop = context;
    if (toolkit_menu_key(&desktop->menu, key)) return 1;
    if (desktop->renaming >= 0) {
        if (key->keysym == XKB_KEY_Return || key->keysym == XKB_KEY_KP_Enter) rename_finish(desktop);
        else if (key->keysym == XKB_KEY_Escape) desktop->renaming = -1;
        else return 0;
        return 1;
    }
    int file = desktop->selected >= 2;
    if (key->keysym == XKB_KEY_F5) icons_scan(desktop);
    else if (key->keysym == XKB_KEY_F2 && file) rename_begin(desktop, desktop->selected);
    else if (key->keysym == XKB_KEY_Delete && file) icon_trash(desktop, desktop->selected);
    else if (key->keysym == XKB_KEY_Escape) desktop->selected = -1;
    else return 0;
    return 1;
}

int main(void) {
    static desktop_t desktop = { .selected = -1, .renaming = -1 };
    signal(SIGCHLD, SIG_IGN);              /* started programs are never waited for */
    session_user_read(&desktop.user);
    session_home_path(&desktop.user, "Desktop", desktop.folder, sizeof(desktop.folder));
    if (desktop.user.user_name[0]) mkdir(desktop.folder, 0755);
    if (applications_load(&desktop.applications) < 0) return 1;
    toolkit_layer_t layer = { TOOLKIT_LAYER_BACKGROUND, TOOLKIT_ANCHOR_TOP | TOOLKIT_ANCHOR_BOTTOM | TOOLKIT_ANCHOR_LEFT | TOOLKIT_ANCHOR_RIGHT, 0, 0, -1,
                              TOOLKIT_KEYBOARD_ON_DEMAND, "desktop" };
    desktop.window = toolkit_window_create(&(toolkit_window_options_t){
        .title = "Desktop", .handlers = { desktop_draw, desktop_key, &desktop }, .app_id = "ocarina-desktop", .layer = &layer });
    if (!desktop.window) {
        fprintf(stderr, "[shell] desktop: no Wayland compositor\n");
        return 1;
    }
    toolkit_window_follow_accessibility(desktop.window);
    icons_scan(&desktop);
    folders_watch(&desktop);
    int result = toolkit_window_run(desktop.window);
    applications_free(&desktop.applications);
    return result;
}
