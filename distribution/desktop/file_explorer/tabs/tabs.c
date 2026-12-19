/* distribution/desktop/file_explorer/tabs/tabs.c — tabs in the title bar, each with its own Back and Forward history. */
#include "file_explorer/file_explorer.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <unistd.h>

#define TAB_WIDTH          220.0f
#define TAB_MINIMUM_WIDTH  120.0f
#define TAB_HEIGHT         34.0f
#define TAB_RADIUS         8.0f
#define TAB_LEFT           8.0f
#define TAB_PADDING        12.0f
#define TAB_ICON_SIZE      16.0f
#define TAB_TEXT_SIZE      13.0f
#define TAB_CLOSE_SIZE     24.0f
#define TAB_CLOSE_ICON     16.0f
#define CAPTION_SPACE      (3 * 46.0f)
#define NEW_TAB_SIZE       32.0f
#define TAB_HOVER_FILL     0x0AFFFFFFu
#define WATCH_EVENTS       (IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_CLOSE_WRITE | IN_ATTRIB)

static explorer_tab_t *tab_current(explorer_t *explorer) {
    return &explorer->tabs[explorer->active_tab];
}

static void watch_follow(explorer_t *explorer) {
    if (explorer->watch < 0) return;
    if (explorer->watched >= 0) inotify_rm_watch(explorer->watch, explorer->watched);
    explorer->watched = explorer->listing.kind == LOCATION_FOLDER ? inotify_add_watch(explorer->watch, explorer->listing.path, WATCH_EVENTS) : -1;
}

/* Loads the current tab's location as a fresh page: no selection, scrolled to the top. */
static void location_show(explorer_t *explorer) {
    explorer->listing.search[0] = 0;
    if (listing_load(&explorer->listing, tab_current(explorer)->path) < 0)
        explorer_status(explorer, "Cannot open %s: %s", tab_current(explorer)->path, strerror(explorer->listing.error));
    explorer->scroll = 0;
    explorer->cursor = explorer->anchor = explorer->renaming = -1;
    explorer->editing_address = 0;
    explorer->focus_content = 1;
    watch_follow(explorer);
    listing_load(&explorer->drives, LISTING_COMPUTER);
    char name[LISTING_NAME_CAPACITY];
    listing_location_name(explorer->listing.path, explorer->user.home, name, sizeof(name));
    toolkit_window_set_title(explorer->window, name);
}

static void history_clear(char **paths, int *count) {
    for (int index = 0; index < *count; index++) free(paths[index]);
    *count = 0;
}

/* Pushes a path, dropping the oldest when the history is full. */
static void history_push(char **paths, int *count, char *path) {
    if (*count == HISTORY_LIMIT) {
        free(paths[0]);
        memmove(paths, paths + 1, sizeof(paths[0]) * (HISTORY_LIMIT - 1));
        (*count)--;
    }
    paths[(*count)++] = path;
}

void tabs_open(explorer_t *explorer, const char *path) {
    if (explorer->tab_count == TAB_LIMIT) { explorer_status(explorer, "Close a tab first: %d tabs are open", TAB_LIMIT); return; }
    char *copy = strdup(path);
    if (!copy) return;
    explorer->tabs[explorer->tab_count] = (explorer_tab_t){ .path = copy };
    explorer->active_tab = explorer->tab_count++;
    location_show(explorer);
}

void tabs_close(explorer_t *explorer, int index) {
    explorer_tab_t *tab = &explorer->tabs[index];
    if (explorer->tab_count == 1) { toolkit_window_close(explorer->window); return; }
    free(tab->path);
    history_clear(tab->back, &tab->back_count);
    history_clear(tab->forward, &tab->forward_count);
    memmove(tab, tab + 1, sizeof(*tab) * (size_t)(explorer->tab_count - index - 1));
    explorer->tab_count--;
    if (explorer->active_tab > index || explorer->active_tab == explorer->tab_count) explorer->active_tab--;
    location_show(explorer);
}

void tabs_select(explorer_t *explorer, int index) {
    if (index == explorer->active_tab || index < 0 || index >= explorer->tab_count) return;
    explorer->active_tab = index;
    location_show(explorer);
}

void explorer_navigate(explorer_t *explorer, const char *path) {
    explorer_tab_t *tab = tab_current(explorer);
    if (strcmp(path, tab->path) == 0) { explorer_refresh(explorer); return; }
    int special = strcmp(path, LISTING_COMPUTER) == 0 || strcmp(path, LISTING_TRASH) == 0;
    if (!special && access(path, R_OK | X_OK) < 0) { explorer_status(explorer, "Cannot open %s: %s", path, strerror(errno)); return; }
    char *copy = strdup(path);
    if (!copy) return;
    history_push(tab->back, &tab->back_count, tab->path);
    history_clear(tab->forward, &tab->forward_count);
    tab->path = copy;
    location_show(explorer);
}

void explorer_back(explorer_t *explorer) {
    explorer_tab_t *tab = tab_current(explorer);
    if (tab->back_count == 0) return;
    history_push(tab->forward, &tab->forward_count, tab->path);
    tab->path = tab->back[--tab->back_count];
    location_show(explorer);
}

void explorer_forward(explorer_t *explorer) {
    explorer_tab_t *tab = tab_current(explorer);
    if (tab->forward_count == 0) return;
    history_push(tab->back, &tab->back_count, tab->path);
    tab->path = tab->forward[--tab->forward_count];
    location_show(explorer);
}

void explorer_up(explorer_t *explorer) {
    const char *path = tab_current(explorer)->path;
    if (strcmp(path, LISTING_TRASH) == 0) { explorer_navigate(explorer, explorer->user.home); return; }
    if (path[0] != '/' || strcmp(path, "/") == 0) { explorer_navigate(explorer, LISTING_COMPUTER); return; }
    char parent[LISTING_PATH_CAPACITY];
    snprintf(parent, sizeof(parent), "%s", path);
    char *slash = strrchr(parent, '/');
    if (slash == parent) parent[1] = 0;
    else *slash = 0;
    explorer_navigate(explorer, parent);
}

static int name_compare(const void *left, const void *right) {
    return strcmp(*(char *const *)left, *(char *const *)right);
}

/* The selection survives by name: the selected names sorted once, each new entry found by binary search. */
void explorer_refresh(explorer_t *explorer) {
    listing_t *listing = &explorer->listing;
    int selected = content_selected_count(explorer);
    char **names = selected ? malloc(sizeof(char *) * (size_t)selected) : NULL;
    int count = 0;
    for (int index = 0; names && index < listing->count; index++)
        if (listing->entries[index].selected) names[count] = strdup(listing->entries[index].name), count += names[count] != NULL;
    if (names) qsort(names, (size_t)count, sizeof(char *), name_compare);
    char search[sizeof(listing->search)];
    memcpy(search, listing->search, sizeof(search));
    listing_load(listing, tab_current(explorer)->path);
    memcpy(listing->search, search, sizeof(search));
    for (int index = 0; names && index < listing->count; index++) {
        const char *key = listing->entries[index].name;
        listing->entries[index].selected = bsearch(&key, names, (size_t)count, sizeof(char *), name_compare) != NULL;
    }
    listing_arrange(listing);
    for (int index = 0; index < count; index++) free(names[index]);
    free(names);
    if (explorer->cursor >= listing->visible_count) explorer->cursor = listing->visible_count - 1;
}

static const char *location_icon(const char *path) {
    if (strcmp(path, LISTING_COMPUTER) == 0) return "ic_fluent_laptop_20_regular";
    if (strcmp(path, LISTING_TRASH) == 0) return "ic_fluent_bin_recycle_20_regular";
    return "ic_fluent_folder_20_regular";
}

/* Returns 1 when the tab's close button was used. */
static int tab_draw(toolkit_canvas_t *canvas, explorer_t *explorer, int index, const toolkit_rectangle_t *area) {
    int active = index == explorer->active_tab;
    char name[LISTING_NAME_CAPACITY];
    listing_location_name(explorer->tabs[index].path, explorer->user.home, name, sizeof(name));
    toolkit_next(canvas, &(toolkit_next_t){ name, 0, TOOLKIT_ROLE_TAB });
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ *area, TOOLKIT_REGION_FOCUSABLE | (active ? TOOLKIT_REGION_CHECKED : 0), NULL, 0 });
    toolkit_color_t fill = active ? TOOLBAR_FILL : (state & TOOLKIT_HOVERED) ? TAB_HOVER_FILL : 0;
    if (fill) {
        toolkit_clip_t saved = toolkit_clip_narrow(canvas, area);
        toolkit_draw_box(canvas, &(toolkit_box_t){ { area->x, area->y, area->width, area->height + TAB_RADIUS }, TAB_RADIUS, fill, NULL, 0, 0 });
        toolkit_clip_restore(canvas, &saved);
    }
    float centre = area->y + area->height / 2, x = area->x + TAB_PADDING;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ location_icon(explorer->tabs[index].path), { x, centre - TAB_ICON_SIZE / 2, TAB_ICON_SIZE, TAB_ICON_SIZE },
                                                 TOOLKIT_COLOR_TEXT_PRIMARY });
    x += TAB_ICON_SIZE + TAB_PADDING * 0.75f;
    toolkit_rectangle_t close = { area->x + area->width - TAB_PADDING / 2 - TAB_CLOSE_SIZE, centre - TAB_CLOSE_SIZE / 2, TAB_CLOSE_SIZE, TAB_CLOSE_SIZE };
    toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ name, x, centre - toolkit_text_line_height(canvas, TAB_TEXT_SIZE) / 2, TAB_TEXT_SIZE,
                                                         active ? TOOLKIT_WEIGHT_SEMIBOLD : TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, close.x - x });
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, area, TAB_RADIUS);
    char close_name[LISTING_NAME_CAPACITY + 16];
    snprintf(close_name, sizeof(close_name), "Close %s", name);
    toolkit_next(canvas, &(toolkit_next_t){ close_name, 0, TOOLKIT_ROLE_BUTTON });
    uint32_t close_state = toolkit_region(canvas, &(toolkit_region_t){ close, TOOLKIT_REGION_FOCUSABLE, NULL, 0 });
    if (close_state & (TOOLKIT_HOVERED | TOOLKIT_FOCUSED)) toolkit_draw_box(canvas, &(toolkit_box_t){ close, CONTROL_RADIUS, TAB_HOVER_FILL, NULL, 0, 0 });
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_dismiss_16_regular", { close.x + (TAB_CLOSE_SIZE - TAB_CLOSE_ICON) / 2, close.y + (TAB_CLOSE_SIZE - TAB_CLOSE_ICON) / 2,
                                                                                    TAB_CLOSE_ICON, TAB_CLOSE_ICON }, TOOLKIT_COLOR_TEXT_SECONDARY });
    if (close_state & TOOLKIT_ACTIVATED) return 1;
    if (state & TOOLKIT_ACTIVATED) tabs_select(explorer, index);
    return 0;
}

void tabs_draw(toolkit_canvas_t *canvas, explorer_t *explorer) {
    float width = toolkit_canvas_width(canvas);
    toolkit_draw_box(canvas, &(toolkit_box_t){ { 0, 0, width, TAB_STRIP_HEIGHT }, 0, TAB_STRIP_FILL, NULL, 0, 0 });
    toolkit_title_bar(canvas, &(toolkit_title_bar_t){ " ", NULL });
    float space = width - CAPTION_SPACE - NEW_TAB_SIZE - 3 * TAB_LEFT, tab_width = space / (float)explorer->tab_count;
    tab_width = tab_width > TAB_WIDTH ? TAB_WIDTH : tab_width < TAB_MINIMUM_WIDTH ? TAB_MINIMUM_WIDTH : tab_width;
    float x = TAB_LEFT, top = TAB_STRIP_HEIGHT - TAB_HEIGHT;
    int closed = -1;
    for (int index = 0; index < explorer->tab_count && x + tab_width <= width - CAPTION_SPACE - NEW_TAB_SIZE; index++, x += tab_width)
        if (tab_draw(canvas, explorer, index, &(toolkit_rectangle_t){ x, top, tab_width, TAB_HEIGHT })) closed = index;
    toolkit_rectangle_t add = { x + TAB_LEFT / 2, top + (TAB_HEIGHT - NEW_TAB_SIZE) / 2, NEW_TAB_SIZE, NEW_TAB_SIZE };
    toolkit_next(canvas, &(toolkit_next_t){ "New tab", 0, TOOLKIT_ROLE_BUTTON });
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ add, TOOLKIT_REGION_FOCUSABLE, NULL, 0 });
    if (state & (TOOLKIT_HOVERED | TOOLKIT_FOCUSED)) toolkit_draw_box(canvas, &(toolkit_box_t){ add, CONTROL_RADIUS, TAB_HOVER_FILL, NULL, 0, 0 });
    float inset = (NEW_TAB_SIZE - TAB_ICON_SIZE) / 2;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_add_20_regular", { add.x + inset, add.y + inset, TAB_ICON_SIZE, TAB_ICON_SIZE }, TOOLKIT_COLOR_TEXT_PRIMARY });
    if (state & TOOLKIT_ACTIVATED) tabs_open(explorer, explorer->user.home);
    if (closed >= 0) tabs_close(explorer, closed);
}
