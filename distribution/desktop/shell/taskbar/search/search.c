/* distribution/desktop/shell/taskbar/search/search.c — the search flyout of docs/design/search-flyout-mockup.png (docs/desktop/shell.md#search). */
#include "taskbar/taskbar.h"
#include "file_types/file_types.h"
#include "settings_pages/settings_pages.h"
#include "size_text/size_text.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define FLYOUT_WIDTH         1040.0f       /* .search-flyout */
#define FLYOUT_HEIGHT        700.0f
#define FLYOUT_MARGIN        12.0f
#define FLYOUT_RADIUS        8.0f
#define FLYOUT_FILL          0xF2242424u
#define FIELD_TOP            22.0f         /* .search-flyout .start-search */
#define FIELD_SIDE           26.0f
#define FIELD_HEIGHT         44.0f
#define FIELD_TEXT_SIZE      15.0f
#define FILTER_TOP           12.0f         /* .search-filters */
#define FILTER_HEIGHT        34.0f
#define FILTER_PADDING       14.0f
#define FILTER_GAP           6.0f
#define FILTER_BOTTOM        12.0f
#define FILTER_SELECTED_TEXT 0xFF7FD4FFu
#define RESULTS_GAP          16.0f         /* .search-results */
#define RESULTS_BOTTOM       22.0f
#define SECTION_HEIGHT       34.0f         /* .result-section-title */
#define SECTION_INSET        12.0f
#define SECTION_BASELINE_GAP 4.0f
#define ROW_HEIGHT           44.0f         /* .result */
#define ROW_PADDING          12.0f
#define ROW_ICON_SIZE        24.0f
#define ROW_ICON_GAP         14.0f
#define ROW_RADIUS           6.0f
#define TOP_HEIGHT           64.0f         /* .result.top */
#define TOP_ICON_SIZE        38.0f
#define TOP_NAME_SIZE        16.0f
#define TEXT_SIZE            14.0f
#define DETAIL_SIZE          13.0f
#define HOVER_FILL           0x14FFFFFFu
#define PREVIEW_WIDTH        400.0f        /* .result-preview */
#define PREVIEW_TOP          28.0f
#define PREVIEW_SIDE         22.0f
#define PREVIEW_ICON_SIZE    76.0f
#define PREVIEW_TITLE_SIZE   22.0f
#define PREVIEW_GAP          14.0f
#define PREVIEW_LINE_GAP     6.0f
#define ACTION_HEIGHT        44.0f         /* .preview-action */
#define ACTION_ICON_SIZE     20.0f
#define SECTION_ROWS_IN_ALL  5             /* rows per kind under All; a tab of its own lists as many as fit */
#define INDEX_DEPTH          5             /* folders below the home folder that search reads */
#define INDEX_LIMIT          4096
#define INDEX_START          256
#define POOL_START           16384u
#define PATH_CAPACITY        512
#define MIDDLE_DOT           " \xC2\xB7 "

static const char *const tab_titles[SEARCH_TAB_COUNT] = { "All", "Apps", "Documents", "Settings", "Folders" };
static const char *const section_titles[] = { "Apps", "Settings", "Documents", "Folders" };

/* ── The home folder index: built when the flyout opens, freed when it closes ── */

static uint32_t pool_add(search_t *search, const char *text) {
    size_t length = strlen(text) + 1;
    if (search->pool_length + length > search->pool_capacity) {
        uint32_t capacity = search->pool_capacity ? search->pool_capacity : POOL_START;
        while (search->pool_length + length > capacity) capacity *= 2;
        char *grown = realloc(search->pool, capacity);
        if (!grown) return UINT32_MAX;
        search->pool = grown;
        search->pool_capacity = capacity;
    }
    uint32_t offset = search->pool_length;
    memcpy(search->pool + offset, text, length);
    search->pool_length += (uint32_t)length;
    return offset;
}

static void file_add(search_t *search, const char *relative, const struct stat *status) {
    if (search->file_count == search->file_capacity) {
        int capacity = search->file_capacity ? search->file_capacity * 2 : INDEX_START;
        search_file_t *grown = realloc(search->files, sizeof(*grown) * (size_t)capacity);
        if (!grown) return;
        search->files = grown;
        search->file_capacity = capacity;
    }
    uint32_t path = pool_add(search, relative);
    if (path == UINT32_MAX) return;
    const char *slash = strrchr(relative, '/');
    search->files[search->file_count++] = (search_file_t){ path, path + (uint32_t)(slash ? slash + 1 - relative : 0), (uint64_t)status->st_size,
                                                           S_ISDIR(status->st_mode) };
}

/* Depth first below the home folder, hidden entries left out, at most INDEX_LIMIT entries. */
static void index_walk(search_t *search, const char *home, const char *relative, int depth) {
    char path[PATH_CAPACITY];
    if (snprintf(path, sizeof(path), "%s%s%s", home, relative[0] ? "/" : "", relative) >= (int)sizeof(path)) return;
    DIR *directory = opendir(path);
    if (!directory) return;
    struct dirent *entry;
    while ((entry = readdir(directory)) && search->file_count < INDEX_LIMIT) {
        if (entry->d_name[0] == '.') continue;
        char child[PATH_CAPACITY], full[PATH_CAPACITY];
        struct stat status;
        if (snprintf(child, sizeof(child), "%s%s%s", relative, relative[0] ? "/" : "", entry->d_name) >= (int)sizeof(child)) continue;
        if (snprintf(full, sizeof(full), "%s/%s", home, child) >= (int)sizeof(full) || lstat(full, &status) != 0) continue;
        if (!S_ISDIR(status.st_mode) && !S_ISREG(status.st_mode)) continue;
        file_add(search, child, &status);
        if (S_ISDIR(status.st_mode) && depth + 1 < INDEX_DEPTH) index_walk(search, home, child, depth + 1);
    }
    closedir(directory);
}

static void index_free(search_t *search) {
    free(search->files);
    free(search->pool);
    search->files = NULL;
    search->pool = NULL;
    search->file_count = search->file_capacity = 0;
    search->pool_length = search->pool_capacity = 0;
}

/* ── Matching ──────────────────────────────────────────────────────────── */

static int result_add(search_t *search, search_result_kind_t kind, int index) {
    if (search->result_count >= SEARCH_RESULT_LIMIT) return 0;
    search->results[search->result_count++] = (search_result_t){ kind, index };
    return 1;
}

static int kind_shown(search_tab_t tab, search_result_kind_t kind) {
    static const search_tab_t tabs[] = { SEARCH_TAB_APPS, SEARCH_TAB_SETTINGS, SEARCH_TAB_DOCUMENTS, SEARCH_TAB_FOLDERS };
    return tab == SEARCH_TAB_ALL || tabs[kind] == tab;
}

static int kind_match(taskbar_t *taskbar, search_result_kind_t kind, int limit) {
    search_t *search = &taskbar->search;
    int found = 0;
    if (kind == SEARCH_RESULT_APPLICATION)
        for (int index = 0; index < taskbar->applications.count && found < limit; index++)
            found += application_matches(&taskbar->applications.entries[index], search->query) && result_add(search, kind, index);
    else if (kind == SEARCH_RESULT_SETTING)
        for (int index = 0; index < SETTINGS_PAGE_COUNT && found < limit; index++)
            found += settings_page_matches(&settings_pages[index], search->query) && result_add(search, kind, index);
    else
        for (int index = 0; index < search->file_count && found < limit; index++) {
            const search_file_t *file = &search->files[index];
            if (file->folder == (kind == SEARCH_RESULT_FOLDER) && strcasestr(search->pool + file->name, search->query))
                found += result_add(search, kind, index);
        }
    return found;
}

/* Apps first, then Settings pages, documents and folders: the first one is the top result. */
static void results_match(taskbar_t *taskbar) {
    search_t *search = &taskbar->search;
    search->result_count = search->selected = 0;
    snprintf(search->matched_query, sizeof(search->matched_query), "%s", search->query);
    search->matched_tab = search->tab;
    if (!search->query[0]) return;
    int limit = search->tab == SEARCH_TAB_ALL ? SECTION_ROWS_IN_ALL : SEARCH_RESULT_LIMIT;
    for (search_result_kind_t kind = SEARCH_RESULT_APPLICATION; kind <= SEARCH_RESULT_FOLDER; kind++)
        if (kind_shown(search->tab, kind)) kind_match(taskbar, kind, limit);
}

/* ── What a result shows and does ──────────────────────────────────────── */

typedef struct {
    const char          *name, *icon, *kind_name;
    char                 detail[PATH_CAPACITY];   /* the folder it is in and its size, or "Settings" */
    const application_t *application;
} result_view_t;

static void file_path(const taskbar_t *taskbar, const search_file_t *file, char *path, int capacity) {
    snprintf(path, (size_t)capacity, "%s/%s", taskbar->user.home, taskbar->search.pool + file->path);
}

static void file_view(const taskbar_t *taskbar, const search_file_t *file, result_view_t *view) {
    const char *name = taskbar->search.pool + file->name;
    file_type_t type = file_type_of(name, file->folder);
    view->name = name;
    view->icon = type.icon;
    view->kind_name = type.name;
    int folder_length = (int)(file->name - file->path) - 1;
    char size[24] = "";
    if (!file->folder) size_text(file->size, size, sizeof(size));
    if (folder_length > 0) snprintf(view->detail, sizeof(view->detail), "%.*s%s%s", folder_length, taskbar->search.pool + file->path, size[0] ? MIDDLE_DOT : "", size);
    else snprintf(view->detail, sizeof(view->detail), "Home%s%s", size[0] ? MIDDLE_DOT : "", size);
}

static result_view_t result_view(const taskbar_t *taskbar, const search_result_t *result) {
    result_view_t view = { 0 };
    if (result->kind == SEARCH_RESULT_APPLICATION) {
        view.application = &taskbar->applications.entries[result->index];
        view.name = view.application->name;
        view.kind_name = "App";
    } else if (result->kind == SEARCH_RESULT_SETTING) {
        const settings_page_entry_t *page = &settings_pages[result->index];
        view.name = page->title;
        view.icon = page->icon;
        view.kind_name = "Settings page";
        snprintf(view.detail, sizeof(view.detail), "Settings");
    } else {
        file_view(taskbar, &taskbar->search.files[result->index], &view);
    }
    return view;
}

static void view_icon_draw(toolkit_canvas_t *canvas, const result_view_t *view, const toolkit_rectangle_t *area) {
    if (view->application) application_icon_draw(canvas, view->application, area);
    else toolkit_draw_icon(canvas, &(toolkit_icon_t){ view->icon, *area, TOOLKIT_COLOR_TEXT_PRIMARY });
}

static void result_open(taskbar_t *taskbar, const search_result_t *result) {
    char path[PATH_CAPACITY];
    if (result->kind == SEARCH_RESULT_APPLICATION) {
        application_launch(&taskbar->applications.entries[result->index], NULL);
    } else if (result->kind == SEARCH_RESULT_SETTING) {
        taskbar_settings_open(taskbar, settings_pages[result->index].argument);
    } else {
        file_path(taskbar, &taskbar->search.files[result->index], path, sizeof(path));
        applications_launch_id(&taskbar->applications, "ocarina-files", path);
    }
    search_close(taskbar);
}

static void location_open(taskbar_t *taskbar, const search_result_t *result) {
    char path[PATH_CAPACITY];
    file_path(taskbar, &taskbar->search.files[result->index], path, sizeof(path));
    char *slash = strrchr(path, '/');
    if (slash) *slash = 0;
    applications_launch_id(&taskbar->applications, "ocarina-files", path);
    search_close(taskbar);
}

/* ── Drawing ───────────────────────────────────────────────────────────── */

static uint32_t row_region(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area, const char *name, int chosen) {
    toolkit_next(canvas, &(toolkit_next_t){ name, 0, TOOLKIT_ROLE_LIST_ITEM });
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ *area, TOOLKIT_REGION_FOCUSABLE | (chosen ? TOOLKIT_REGION_CHECKED : 0), NULL, 0 });
    toolkit_color_t fill = chosen ? TOOLKIT_COLOR_ACCENT_TINT : (state & (TOOLKIT_HOVERED | TOOLKIT_FOCUSED)) ? HOVER_FILL : 0;
    if (fill) toolkit_draw_box(canvas, &(toolkit_box_t){ *area, ROW_RADIUS, fill, NULL, 0, 0 });
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, area, ROW_RADIUS);
    return state;
}

static void filters_draw(toolkit_canvas_t *canvas, search_t *search, float x, float y) {
    for (int tab = 0; tab < SEARCH_TAB_COUNT; tab++) {
        int chosen = (int)search->tab == tab;
        toolkit_text_t text = { tab_titles[tab], 0, 0, TEXT_SIZE, chosen ? TOOLKIT_WEIGHT_SEMIBOLD : TOOLKIT_WEIGHT_REGULAR,
                                chosen ? FILTER_SELECTED_TEXT : TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
        toolkit_rectangle_t chip = { x, y, toolkit_text_width(canvas, &text) + 2 * FILTER_PADDING, FILTER_HEIGHT };
        toolkit_next(canvas, &(toolkit_next_t){ tab_titles[tab], 0, TOOLKIT_ROLE_TAB });
        uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ chip, TOOLKIT_REGION_FOCUSABLE | (chosen ? TOOLKIT_REGION_CHECKED : 0), NULL, 0 });
        toolkit_color_t fill = chosen ? TOOLKIT_COLOR_ACCENT_TINT : (state & TOOLKIT_HOVERED) ? HOVER_FILL : 0;
        if (fill) toolkit_draw_box(canvas, &(toolkit_box_t){ chip, FILTER_HEIGHT / 2, fill, NULL, 0, 0 });
        text.x = chip.x + FILTER_PADDING;
        text.y = y + (FILTER_HEIGHT - toolkit_text_line_height(canvas, TEXT_SIZE)) / 2;
        toolkit_draw_text(canvas, &text);
        if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, &chip, FILTER_HEIGHT / 2);
        if (state & TOOLKIT_ACTIVATED) search->tab = (search_tab_t)tab;
        x += chip.width + FILTER_GAP;
    }
}

static void section_title_draw(toolkit_canvas_t *canvas, const char *title, float x, float y) {
    float text_y = y + SECTION_HEIGHT - toolkit_text_line_height(canvas, TEXT_SIZE) - SECTION_BASELINE_GAP;
    toolkit_draw_text(canvas, &(toolkit_text_t){ title, x + SECTION_INSET, text_y, TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
}

/* A click shows the result in the preview, a double click or Enter opens it. */
static void row_choose(taskbar_t *taskbar, int index, uint32_t state) {
    if (!(state & TOOLKIT_ACTIVATED)) return;
    if (state & TOOLKIT_DOUBLE) result_open(taskbar, &taskbar->search.results[index]);
    else taskbar->search.selected = index;
}

/* The top result: a taller row with the kind below the name. */
static void top_row_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar, const toolkit_rectangle_t *area) {
    search_t *search = &taskbar->search;
    result_view_t view = result_view(taskbar, &search->results[0]);
    uint32_t state = row_region(canvas, area, view.name, search->selected == 0);
    view_icon_draw(canvas, &view, &(toolkit_rectangle_t){ area->x + ROW_PADDING, area->y + (area->height - TOP_ICON_SIZE) / 2, TOP_ICON_SIZE, TOP_ICON_SIZE });
    float text_x = area->x + ROW_PADDING + TOP_ICON_SIZE + ROW_ICON_GAP, width = area->x + area->width - ROW_PADDING - text_x;
    float name_height = toolkit_text_line_height(canvas, TOP_NAME_SIZE), detail_height = toolkit_text_line_height(canvas, DETAIL_SIZE);
    float y = area->y + (area->height - name_height - detail_height) / 2;
    char detail[PATH_CAPACITY + 32];
    snprintf(detail, sizeof(detail), "%s%s%s", view.kind_name, view.detail[0] ? MIDDLE_DOT : "", view.detail);
    toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ view.name, text_x, y, TOP_NAME_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, width });
    toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ detail, text_x, y + name_height, DETAIL_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, width });
    row_choose(taskbar, 0, state);
}

static void row_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar, int index, const toolkit_rectangle_t *area) {
    search_t *search = &taskbar->search;
    result_view_t view = result_view(taskbar, &search->results[index]);
    uint32_t state = row_region(canvas, area, view.name, search->selected == index);
    view_icon_draw(canvas, &view, &(toolkit_rectangle_t){ area->x + ROW_PADDING, area->y + (area->height - ROW_ICON_SIZE) / 2, ROW_ICON_SIZE, ROW_ICON_SIZE });
    toolkit_text_t detail = { view.detail, 0, area->y + (area->height - toolkit_text_line_height(canvas, DETAIL_SIZE)) / 2, DETAIL_SIZE,
                              TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, area->width / 2 };
    float detail_width = view.detail[0] ? toolkit_text_width(canvas, &(toolkit_text_t){ view.detail, 0, 0, DETAIL_SIZE, TOOLKIT_WEIGHT_REGULAR, 0, 0 }) : 0;
    if (detail_width > detail.maximum_width) detail_width = detail.maximum_width;
    detail.x = area->x + area->width - ROW_PADDING - detail_width;
    if (view.detail[0]) toolkit_draw_text_fitted(canvas, &detail);
    float text_x = area->x + ROW_PADDING + ROW_ICON_SIZE + ROW_ICON_GAP;
    toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ view.name, text_x, area->y + (area->height - toolkit_text_line_height(canvas, TEXT_SIZE)) / 2, TEXT_SIZE,
                                                         TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, detail.x - ROW_PADDING - text_x });
    row_choose(taskbar, index, state);
}

static void list_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar, const toolkit_rectangle_t *list) {
    search_t *search = &taskbar->search;
    float y = list->y, bottom = list->y + list->height;
    if (search->result_count == 0) {
        const char *hint = search->query[0] ? "Nothing found. Check the spelling or try another word." : "Type to search apps, settings, documents and folders.";
        toolkit_draw_text(canvas, &(toolkit_text_t){ hint, list->x + SECTION_INSET, y + SECTION_HEIGHT / 2, TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR,
                                                     TOOLKIT_COLOR_TEXT_SECONDARY, list->width });
        return;
    }
    section_title_draw(canvas, "Top result", list->x, y);
    y += SECTION_HEIGHT;
    top_row_draw(canvas, taskbar, &(toolkit_rectangle_t){ list->x, y, list->width, TOP_HEIGHT });
    y += TOP_HEIGHT;
    int kind = -1;
    for (int index = 1; index < search->result_count; index++) {
        int heading = (int)search->results[index].kind != kind;
        if (y + ROW_HEIGHT + (heading ? SECTION_HEIGHT : 0) > bottom) break;
        if (heading) {
            kind = (int)search->results[index].kind;
            section_title_draw(canvas, section_titles[kind], list->x, y);
            y += SECTION_HEIGHT;
        }
        row_draw(canvas, taskbar, index, &(toolkit_rectangle_t){ list->x, y, list->width, ROW_HEIGHT });
        y += ROW_HEIGHT;
    }
}

static int action_draw(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area, const char *icon, const char *label) {
    uint32_t state = row_region(canvas, area, label, 0);
    float icon_y = area->y + (area->height - ACTION_ICON_SIZE) / 2, text_y = area->y + (area->height - toolkit_text_line_height(canvas, TEXT_SIZE)) / 2;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ icon, { area->x + ROW_PADDING, icon_y, ACTION_ICON_SIZE, ACTION_ICON_SIZE }, TOOLKIT_COLOR_TEXT_PRIMARY });
    toolkit_draw_text(canvas, &(toolkit_text_t){ label, area->x + 2 * ROW_PADDING + ACTION_ICON_SIZE, text_y, TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
    return (state & TOOLKIT_ACTIVATED) != 0;
}

/* Pin to Start and Pin to taskbar for a program, Open file location for a document or folder. */
static void actions_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar, const search_result_t *result, toolkit_rectangle_t row) {
    if (result->kind == SEARCH_RESULT_DOCUMENT || result->kind == SEARCH_RESULT_FOLDER) {
        if (action_draw(canvas, &row, "ic_fluent_folder_open_20_regular", "Open file location")) location_open(taskbar, result);
        return;
    }
    if (result->kind != SEARCH_RESULT_APPLICATION) return;
    start_menu_t *start = &taskbar->start;
    const char *id = taskbar->applications.entries[result->index].id;
    int on_start = applications_pinned_index(start->pinned, start->pinned_count, id) >= 0, on_taskbar = taskbar_pinned(taskbar, id);
    if (action_draw(canvas, &row, on_start ? "ic_fluent_pin_off_20_regular" : "ic_fluent_pin_20_regular", on_start ? "Unpin from Start" : "Pin to Start") &&
        (on_start || start->pinned_count < START_PINNED_LIMIT)) {
        applications_pin_toggle(start->pinned, &start->pinned_count, START_PINNED_LIMIT, id);
        if (applications_pinned_write("start_pinned", start->pinned, start->pinned_count) < 0) fprintf(stderr, "[shell] search: cannot save %s\n", SHELL_SETTINGS_FILE);
    }
    row.y += ACTION_HEIGHT;
    if (action_draw(canvas, &row, on_taskbar ? "ic_fluent_pin_off_20_regular" : "ic_fluent_pin_20_regular", on_taskbar ? "Unpin from taskbar" : "Pin to taskbar") &&
        (on_taskbar || taskbar->pinned_count < TASKBAR_PINNED_LIMIT))
        taskbar_pin_toggle(taskbar, id);
}

/* One line centred in the area; returns the y below it. */
static float centred_line(toolkit_canvas_t *canvas, toolkit_text_t text, const toolkit_rectangle_t *area) {
    float width = toolkit_text_width(canvas, &text);
    text.maximum_width = area->width;
    text.x = area->x + (width < area->width ? (area->width - width) / 2 : 0);
    toolkit_draw_text_fitted(canvas, &text);
    return text.y + toolkit_text_line_height(canvas, text.size) + PREVIEW_LINE_GAP;
}

static void preview_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar, const toolkit_rectangle_t *card) {
    search_t *search = &taskbar->search;
    toolkit_draw_box(canvas, &(toolkit_box_t){ *card, FLYOUT_RADIUS, TOOLKIT_COLOR_CARD, NULL, TOOLKIT_COLOR_STROKE_SUBTLE, 1 });
    if (search->selected >= search->result_count) return;
    const search_result_t *result = &search->results[search->selected];
    result_view_t view = result_view(taskbar, result);
    toolkit_rectangle_t inner = { card->x + PREVIEW_SIDE, card->y + PREVIEW_TOP, card->width - 2 * PREVIEW_SIDE, 0 };
    view_icon_draw(canvas, &view, &(toolkit_rectangle_t){ card->x + (card->width - PREVIEW_ICON_SIZE) / 2, inner.y, PREVIEW_ICON_SIZE, PREVIEW_ICON_SIZE });
    float y = inner.y + PREVIEW_ICON_SIZE + PREVIEW_GAP;
    y = centred_line(canvas, (toolkit_text_t){ view.name, 0, y, PREVIEW_TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 }, &inner);
    y = centred_line(canvas, (toolkit_text_t){ view.kind_name, 0, y, TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 }, &inner);
    if (view.detail[0]) y = centred_line(canvas, (toolkit_text_t){ view.detail, 0, y, DETAIL_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 }, &inner);
    y += PREVIEW_GAP;
    float left = card->x + PREVIEW_SIDE / 2, width = card->width - PREVIEW_SIDE;
    toolkit_draw_box(canvas, &(toolkit_box_t){ { left, y, width, 1 }, 0, TOOLKIT_COLOR_STROKE_SUBTLE, NULL, 0, 0 });
    y += PREVIEW_GAP / 2;
    toolkit_rectangle_t open = { left, y, width, ACTION_HEIGHT };
    if (toolkit_button(canvas, &(toolkit_button_t){ open, "Open", NULL, TOOLKIT_BUTTON_ACCENT, TEXT_SIZE, 0, 0, 0 })) { result_open(taskbar, result); return; }
    actions_draw(canvas, taskbar, result, (toolkit_rectangle_t){ left, y + ACTION_HEIGHT + PREVIEW_GAP / 2, width, ACTION_HEIGHT });
}

static toolkit_rectangle_t flyout_area(const toolkit_canvas_t *canvas) {
    float width = toolkit_canvas_width(canvas), height = toolkit_canvas_height(canvas);
    float flyout_width = width - 2 * FLYOUT_MARGIN < FLYOUT_WIDTH ? width - 2 * FLYOUT_MARGIN : FLYOUT_WIDTH;
    float space = height - TASKBAR_HEIGHT - 2 * FLYOUT_MARGIN, flyout_height = space < FLYOUT_HEIGHT ? space : FLYOUT_HEIGHT;
    return (toolkit_rectangle_t){ (width - flyout_width) / 2, height - TASKBAR_HEIGHT - FLYOUT_MARGIN - flyout_height, flyout_width, flyout_height };
}

void search_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar) {
    search_t *search = &taskbar->search;
    float height = toolkit_canvas_height(canvas), width = toolkit_canvas_width(canvas);
    if (!search->open || height <= TASKBAR_HEIGHT + FLYOUT_MARGIN) return;
    if (toolkit_region(canvas, &(toolkit_region_t){ { 0, 0, width, height - TASKBAR_HEIGHT }, 0, NULL, 0 }) & TOOLKIT_ACTIVATED) { search_close(taskbar); return; }
    toolkit_rectangle_t flyout = flyout_area(canvas);
    toolkit_region(canvas, &(toolkit_region_t){ flyout, 0, NULL, 0 });
    toolkit_draw_box(canvas, &(toolkit_box_t){ flyout, FLYOUT_RADIUS, FLYOUT_FILL, NULL, TOOLKIT_COLOR_STROKE_CONTROL, 1 });
    toolkit_rectangle_t field = { flyout.x + FIELD_SIDE, flyout.y + FIELD_TOP, flyout.width - 2 * FIELD_SIDE, FIELD_HEIGHT };
    if (search->fresh) { toolkit_focus_reset(canvas); toolkit_focus_next(canvas); search->fresh = 0; }
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Search" });
    toolkit_text_field(canvas, &(toolkit_text_field_t){ field, search->query, sizeof(search->query), "Search for apps, settings, documents and folders",
                                                        "ic_fluent_search_20_regular", FIELD_TEXT_SIZE });
    float filters_y = field.y + FIELD_HEIGHT + FILTER_TOP;
    filters_draw(canvas, search, field.x, filters_y);
    if (search->tab != search->matched_tab || strcmp(search->query, search->matched_query) != 0) results_match(taskbar);
    float top = filters_y + FILTER_HEIGHT + FILTER_BOTTOM, bottom = flyout.y + flyout.height - RESULTS_BOTTOM;
    float preview_width = field.width / 2 < PREVIEW_WIDTH ? field.width / 2 : PREVIEW_WIDTH;
    list_draw(canvas, taskbar, &(toolkit_rectangle_t){ field.x, top, field.width - preview_width - RESULTS_GAP, bottom - top });
    preview_draw(canvas, taskbar, &(toolkit_rectangle_t){ field.x + field.width - preview_width, top, preview_width, bottom - top });
}

/* ── Opening, closing and keys ─────────────────────────────────────────── */

void search_open(taskbar_t *taskbar) {
    search_t *search = &taskbar->search;
    start_menu_close(taskbar);
    taskbar->menu.open = 0;
    search->open = search->fresh = 1;
    search->tab = SEARCH_TAB_ALL;
    search->query[0] = 0;
    results_match(taskbar);
    index_walk(search, taskbar->user.home, "", 0);
    start_menu_t *start = &taskbar->start;
    start->pinned_count = applications_pinned_read(&taskbar->applications, "start_pinned", START_DEFAULT_PINNED, start->pinned, START_PINNED_LIMIT);
    taskbar_expand(taskbar, 1);
    printf("[shell] search opened, %d files and folders\n", search->file_count);
    fflush(stdout);
}

void search_close(taskbar_t *taskbar) {
    if (!taskbar->search.open) return;
    taskbar->search.open = 0;
    index_free(&taskbar->search);
    taskbar_expand(taskbar, 0);
}

void search_toggle(taskbar_t *taskbar) {
    if (taskbar->search.open) search_close(taskbar);
    else search_open(taskbar);
}

int search_key(taskbar_t *taskbar, const toolkit_key_t *key) {
    search_t *search = &taskbar->search;
    if (key->keysym == XKB_KEY_XF86Search) { search_toggle(taskbar); return 1; }
    if (!search->open) return 0;
    if (key->keysym == XKB_KEY_Escape) {
        if (search->query[0]) search->query[0] = 0;
        else search_close(taskbar);
        return 1;
    }
    if ((key->keysym == XKB_KEY_Return || key->keysym == XKB_KEY_KP_Enter) && search->selected < search->result_count) {
        result_open(taskbar, &search->results[search->selected]);
        return 1;
    }
    if (key->keysym == XKB_KEY_Down && search->selected + 1 < search->result_count) { search->selected++; return 1; }
    if (key->keysym == XKB_KEY_Up && search->selected > 0) { search->selected--; return 1; }
    return 0;
}
