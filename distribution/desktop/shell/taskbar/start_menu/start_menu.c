/* distribution/desktop/shell/taskbar/start_menu/start_menu.c — the Start menu of docs/design/start-menu-mockup.png. */
#include "taskbar/taskbar.h"
#include "file_types/file_types.h"
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define MENU_WIDTH           660.0f        /* .start-menu */
#define MENU_HEIGHT          680.0f
#define MENU_SCREEN_MARGIN   12.0f
#define MENU_RADIUS          8.0f
#define MENU_FILL            0xF2242424u   /* surface_acrylic without the blur, a little denser */
#define SEARCH_TOP           26.0f         /* .start-search */
#define SEARCH_SIDE          32.0f
#define SEARCH_HEIGHT        36.0f
#define SECTION_SIDE         48.0f         /* .start-section */
#define SECTION_TOP          18.0f
#define HEADER_HEIGHT        28.0f
#define HEADER_GAP           12.0f
#define HEADER_TEXT_SIZE     14.0f
#define PILL_HEIGHT          26.0f         /* .pill-button */
#define PILL_TEXT_SIZE       12.0f
#define PILL_PADDING         10.0f
#define PILL_ICON_SIZE       16.0f
#define GRID_COLUMNS         6
#define TILE_HEIGHT          84.0f         /* .app-tile */
#define TILE_ICON_SIZE       32.0f
#define TILE_TEXT_SIZE       12.0f
#define TILE_GAP             8.0f
#define TILE_ROW_GAP         6.0f
#define RECENT_HEIGHT        54.0f         /* .recommended-item */
#define RECENT_ICON_SIZE     30.0f
#define RECENT_NAME_SIZE     13.0f
#define RECENT_DETAIL_SIZE   12.0f
#define RECENT_COLUMN_GAP    16.0f
#define RECENT_ROW_GAP       4.0f
#define ITEM_PADDING         12.0f
#define FOOTER_HEIGHT        64.0f         /* .start-footer */
#define FOOTER_FILL          0x2E000000u
#define AVATAR_SIZE          34.0f
#define AVATAR_TEXT_SIZE     14.0f
#define USER_TEXT_SIZE       14.0f
#define POWER_SIZE           38.0f
#define POWER_ICON_SIZE      24.0f
#define POWER_MENU_WIDTH     200.0f
#define POWER_ROW_HEIGHT     44.0f
#define POWER_MENU_GAP       6.0f
#define POWER_ICON_SMALL     20.0f
#define LIST_ROW_HEIGHT      44.0f
#define LIST_ICON_SIZE       24.0f
#define LIST_TEXT_SIZE       14.0f
#define LETTER_HEIGHT        36.0f
#define CONTROL_RADIUS       4.0f
#define HOVER_FILL           0x14FFFFFFu
#define PRESSED_FILL         0x0AFFFFFFu
#define POWER_STATE_FILE     "/sys/power/state"
#define SECONDS_PER_DAY      86400

static const char *const recent_folders[] = { "Desktop", "Documents", "Downloads", "Pictures", "Music", "Videos" };

/* ── Recent files: the newest files of the standard folders ───────────── */

/* Keeps the START_RECENT_LIMIT newest: insertion into a short sorted array. */
static void recent_offer(start_menu_t *start, const char *path, time_t modified) {
    int position = start->recent_count;
    while (position > 0 && start->recent[position - 1].modified < modified) position--;
    if (position >= START_RECENT_LIMIT) return;
    int last = start->recent_count < START_RECENT_LIMIT ? start->recent_count : START_RECENT_LIMIT - 1;
    memmove(&start->recent[position + 1], &start->recent[position], sizeof(start->recent[0]) * (size_t)(last - position));
    snprintf(start->recent[position].path, sizeof(start->recent[position].path), "%s", path);
    start->recent[position].modified = modified;
    if (start->recent_count < START_RECENT_LIMIT) start->recent_count++;
}

static void recent_scan(start_menu_t *start, const session_user_t *user) {
    start->recent_count = 0;
    for (size_t folder = 0; folder < sizeof(recent_folders) / sizeof(recent_folders[0]); folder++) {
        char directory_path[START_PATH_CAPACITY];
        session_home_path(user, recent_folders[folder], directory_path, sizeof(directory_path));
        DIR *directory = opendir(directory_path);
        if (!directory) continue;
        struct dirent *entry;
        while ((entry = readdir(directory))) {
            if (entry->d_name[0] == '.') continue;
            char path[START_PATH_CAPACITY];
            struct stat status;
            if (snprintf(path, sizeof(path), "%s/%s", directory_path, entry->d_name) >= (int)sizeof(path)) continue;
            if (stat(path, &status) == 0 && S_ISREG(status.st_mode)) recent_offer(start, path, status.st_mtime);
        }
        closedir(directory);
    }
}

/* "Today 11:58", "Yesterday 21:40" or the date, in the clock settings' formats. */
static void recent_detail(const clock_format_t *clock, time_t modified, char *text, size_t capacity) {
    time_t now = time(NULL), yesterday = now - SECONDS_PER_DAY;
    struct tm when, today, day_before;
    localtime_r(&modified, &when);
    localtime_r(&now, &today);
    localtime_r(&yesterday, &day_before);
    char part[32];
    int same_day = when.tm_year == today.tm_year && when.tm_yday == today.tm_yday;
    if (same_day || (when.tm_year == day_before.tm_year && when.tm_yday == day_before.tm_yday)) {
        clock_format_time(clock, &when, part, sizeof(part));
        snprintf(text, capacity, "%s %s", same_day ? "Today" : "Yesterday", part);
        return;
    }
    clock_format_date(clock, &when, text, capacity);
}

static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

/* ── Opening and closing ───────────────────────────────────────────────── */

void start_menu_open(taskbar_t *taskbar) {
    start_menu_t *start = &taskbar->start;
    search_close(taskbar);
    taskbar->menu.open = 0;
    start->open = start->fresh = 1;
    start->power_open = start->menu.open = 0;
    start->view = START_VIEW_PINNED;
    start->search[0] = 0;
    start->scroll = 0;
    start->pinned_count = applications_pinned_read(&taskbar->applications, "start_pinned", START_DEFAULT_PINNED, start->pinned, START_PINNED_LIMIT);
    recent_scan(start, &taskbar->user);
    clock_format_read(&start->clock);
    taskbar_expand(taskbar, 1);
    printf("[shell] start menu opened\n");
    fflush(stdout);
}

void start_menu_close(taskbar_t *taskbar) {
    if (!taskbar->start.open) return;
    taskbar->start.open = 0;
    taskbar_expand(taskbar, 0);
}

void start_menu_toggle(taskbar_t *taskbar) {
    if (taskbar->start.open) start_menu_close(taskbar);
    else start_menu_open(taskbar);
}

static void launch(taskbar_t *taskbar, const application_t *application, const char *argument) {
    application_launch(application, argument);
    start_menu_close(taskbar);
}

/* ── Drawing pieces ────────────────────────────────────────────────────── */

/* A flat item that lights up under the pointer; returns its state. */
static uint32_t item(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area, const char *name) {
    toolkit_next(canvas, &(toolkit_next_t){ name, 0, TOOLKIT_ROLE_LIST_ITEM });
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ *area, TOOLKIT_REGION_FOCUSABLE, NULL, 0 });
    toolkit_color_t fill = (state & TOOLKIT_PRESSED) ? PRESSED_FILL : (state & (TOOLKIT_HOVERED | TOOLKIT_FOCUSED)) ? HOVER_FILL : 0;
    if (fill) toolkit_draw_box(canvas, &(toolkit_box_t){ *area, CONTROL_RADIUS, fill, NULL, 0, 0 });
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, area, CONTROL_RADIUS);
    return state;
}

/* "All apps >" and "< Back": returns 1 when clicked. */
static int pill(toolkit_canvas_t *canvas, const char *label, int back, float right, float y) {
    toolkit_text_t text = { label, 0, 0, PILL_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
    float width = toolkit_text_width(canvas, &text) + 2 * PILL_PADDING + PILL_ICON_SIZE;
    toolkit_rectangle_t area = { right - width, y, width, PILL_HEIGHT };
    toolkit_next(canvas, &(toolkit_next_t){ label, 0, TOOLKIT_ROLE_BUTTON });
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ area, TOOLKIT_REGION_FOCUSABLE, NULL, 0 });
    toolkit_draw_box(canvas, &(toolkit_box_t){ area, CONTROL_RADIUS, (state & TOOLKIT_HOVERED) ? TOOLKIT_COLOR_CONTROL_HOVER : TOOLKIT_COLOR_CARD_HOVER,
                                               NULL, TOOLKIT_COLOR_STROKE_SUBTLE, 1 });
    float icon_y = y + (PILL_HEIGHT - PILL_ICON_SIZE) / 2;
    const char *icon = back ? "ic_fluent_chevron_left_16_regular" : "ic_fluent_chevron_right_16_regular";
    text.x = back ? area.x + PILL_PADDING + PILL_ICON_SIZE / 2 : area.x + PILL_PADDING;
    text.y = y + (PILL_HEIGHT - toolkit_text_line_height(canvas, PILL_TEXT_SIZE)) / 2;
    toolkit_draw_text(canvas, &text);
    float icon_x = back ? area.x + PILL_PADDING / 2 : area.x + area.width - PILL_PADDING / 2 - PILL_ICON_SIZE;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ icon, { icon_x, icon_y, PILL_ICON_SIZE, PILL_ICON_SIZE }, TOOLKIT_COLOR_TEXT_SECONDARY });
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, &area, CONTROL_RADIUS);
    return (state & TOOLKIT_ACTIVATED) != 0;
}

static void header_text(toolkit_canvas_t *canvas, const char *text, float x, float y) {
    toolkit_draw_text(canvas, &(toolkit_text_t){ text, x, y + (HEADER_HEIGHT - toolkit_text_line_height(canvas, HEADER_TEXT_SIZE)) / 2,
                                                 HEADER_TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
}

/* A right click (or the Menu key) on a program offers pinning it to Start and to the taskbar. */
static void program_menu_offer(toolkit_canvas_t *canvas, start_menu_t *start, const application_t *application, uint32_t state) {
    if (!(state & TOOLKIT_SECONDARY)) return;
    float x, y;
    toolkit_pointer_position(canvas, &x, &y);
    snprintf(start->menu_app_id, sizeof(start->menu_app_id), "%s", application->id);
    toolkit_menu_open(&start->menu, x, y);
}

static void program_menu_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar) {
    start_menu_t *start = &taskbar->start;
    int on_start = applications_pinned_index(start->pinned, start->pinned_count, start->menu_app_id) >= 0, on_taskbar = taskbar_pinned(taskbar, start->menu_app_id);
    const toolkit_menu_item_t items[] = {
        { on_start ? "ic_fluent_pin_off_20_regular" : "ic_fluent_pin_20_regular", on_start ? "Unpin from Start" : "Pin to Start", NULL, 0,
          !on_start && start->pinned_count >= START_PINNED_LIMIT },
        { on_taskbar ? "ic_fluent_pin_off_20_regular" : "ic_fluent_pin_20_regular", on_taskbar ? "Unpin from taskbar" : "Pin to taskbar", NULL, 0,
          !on_taskbar && taskbar->pinned_count >= TASKBAR_PINNED_LIMIT },
    };
    int chosen = toolkit_menu(canvas, &(toolkit_menu_t){ &start->menu, items, 2 });
    if (chosen == 0) {
        applications_pin_toggle(start->pinned, &start->pinned_count, START_PINNED_LIMIT, start->menu_app_id);
        if (applications_pinned_write("start_pinned", start->pinned, start->pinned_count) < 0) fprintf(stderr, "[shell] start menu: cannot save %s\n", SHELL_SETTINGS_FILE);
    } else if (chosen == 1) {
        taskbar_pin_toggle(taskbar, start->menu_app_id);
    }
}

static void tile_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar, const application_t *application, const toolkit_rectangle_t *area) {
    uint32_t state = item(canvas, area, application->name);
    program_menu_offer(canvas, &taskbar->start, application, state);
    float content = TILE_ICON_SIZE + TILE_GAP + toolkit_text_line_height(canvas, TILE_TEXT_SIZE), top = area->y + (area->height - content) / 2;
    application_icon_draw(canvas, application, &(toolkit_rectangle_t){ area->x + (area->width - TILE_ICON_SIZE) / 2, top, TILE_ICON_SIZE, TILE_ICON_SIZE });
    toolkit_text_t label = { application->name, 0, top + TILE_ICON_SIZE + TILE_GAP, TILE_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY,
                             area->width - 2 * TILE_GAP };
    toolkit_text_t measured = label;
    measured.maximum_width = 0;
    float width = toolkit_text_width(canvas, &measured);
    label.x = area->x + (area->width - (width < label.maximum_width ? width : label.maximum_width)) / 2;
    toolkit_draw_text_fitted(canvas, &label);
    if (state & TOOLKIT_ACTIVATED) launch(taskbar, application, NULL);
}

/* Returns the y below the grid. */
static float pinned_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar, const toolkit_rectangle_t *section, float y, float bottom) {
    start_menu_t *start = &taskbar->start;
    header_text(canvas, "Pinned", section->x, y);
    if (pill(canvas, "All apps", 0, section->x + section->width, y + (HEADER_HEIGHT - PILL_HEIGHT) / 2)) { start->view = START_VIEW_ALL; start->scroll = 0; }
    y += HEADER_HEIGHT + HEADER_GAP;
    float column = section->width / GRID_COLUMNS;
    int rows_fitting = (int)((bottom - y + TILE_ROW_GAP) / (TILE_HEIGHT + TILE_ROW_GAP));
    int shown = start->pinned_count < rows_fitting * GRID_COLUMNS ? start->pinned_count : rows_fitting * GRID_COLUMNS;
    for (int index = 0; index < shown; index++) {
        const application_t *application = applications_find(&taskbar->applications, start->pinned[index]);
        if (!application) continue;
        toolkit_rectangle_t area = { section->x + (index % GRID_COLUMNS) * column, y + (index / GRID_COLUMNS) * (TILE_HEIGHT + TILE_ROW_GAP), column, TILE_HEIGHT };
        tile_draw(canvas, taskbar, application, &area);
    }
    int rows = (shown + GRID_COLUMNS - 1) / GRID_COLUMNS;
    return y + rows * (TILE_HEIGHT + TILE_ROW_GAP);
}

static void recent_item_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar, const start_recent_t *recent, const toolkit_rectangle_t *area) {
    const char *name = base_name(recent->path);
    uint32_t state = item(canvas, area, name);
    file_type_t type = file_type_of(name, 0);
    float icon_y = area->y + (area->height - RECENT_ICON_SIZE) / 2;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ type.icon, { area->x + ITEM_PADDING, icon_y, RECENT_ICON_SIZE, RECENT_ICON_SIZE }, TOOLKIT_COLOR_TEXT_PRIMARY });
    char detail[48];
    recent_detail(&taskbar->start.clock, recent->modified, detail, sizeof(detail));
    float text_x = area->x + 2 * ITEM_PADDING + RECENT_ICON_SIZE, text_width = area->x + area->width - ITEM_PADDING - text_x;
    float name_height = toolkit_text_line_height(canvas, RECENT_NAME_SIZE), detail_height = toolkit_text_line_height(canvas, RECENT_DETAIL_SIZE);
    float text_y = area->y + (area->height - name_height - detail_height) / 2;
    toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ name, text_x, text_y, RECENT_NAME_SIZE, TOOLKIT_WEIGHT_MEDIUM, TOOLKIT_COLOR_TEXT_PRIMARY, text_width });
    toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ detail, text_x, text_y + name_height, RECENT_DETAIL_SIZE, TOOLKIT_WEIGHT_REGULAR,
                                                         TOOLKIT_COLOR_TEXT_SECONDARY, text_width });
    if (state & TOOLKIT_ACTIVATED) {
        const application_t *files = applications_find(&taskbar->applications, "ocarina-files");
        if (files) launch(taskbar, files, recent->path);
    }
}

static void recommended_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar, const toolkit_rectangle_t *section, float y, float bottom) {
    start_menu_t *start = &taskbar->start;
    if (start->recent_count == 0 || bottom - y < HEADER_HEIGHT + HEADER_GAP + RECENT_HEIGHT) return;
    header_text(canvas, "Recommended", section->x, y);
    y += HEADER_HEIGHT + HEADER_GAP;
    float column = (section->width - RECENT_COLUMN_GAP) / 2;
    for (int index = 0; index < start->recent_count; index++) {
        float item_y = y + (index / 2) * (RECENT_HEIGHT + RECENT_ROW_GAP);
        if (item_y + RECENT_HEIGHT > bottom) break;
        toolkit_rectangle_t area = { section->x + (index % 2) * (column + RECENT_COLUMN_GAP), item_y, column, RECENT_HEIGHT };
        recent_item_draw(canvas, taskbar, &start->recent[index], &area);
    }
}

static void list_row_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar, const application_t *application, const toolkit_rectangle_t *area) {
    uint32_t state = item(canvas, area, application->name);
    program_menu_offer(canvas, &taskbar->start, application, state);
    application_icon_draw(canvas, application, &(toolkit_rectangle_t){ area->x + ITEM_PADDING, area->y + (area->height - LIST_ICON_SIZE) / 2, LIST_ICON_SIZE, LIST_ICON_SIZE });
    float text_x = area->x + 2 * ITEM_PADDING + LIST_ICON_SIZE;
    toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ application->name, text_x, area->y + (area->height - toolkit_text_line_height(canvas, LIST_TEXT_SIZE)) / 2,
                                                         LIST_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, area->x + area->width - ITEM_PADDING - text_x });
    if (state & TOOLKIT_ACTIVATED) launch(taskbar, application, NULL);
}

/* Every program A to Z with a letter above each group, scrolled inside the area. */
static void all_apps_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar, const toolkit_rectangle_t *section, float y, float bottom) {
    start_menu_t *start = &taskbar->start;
    header_text(canvas, "All apps", section->x, y);
    if (pill(canvas, "Back", 1, section->x + section->width, y + (HEADER_HEIGHT - PILL_HEIGHT) / 2)) { start->view = START_VIEW_PINNED; start->scroll = 0; }
    y += HEADER_HEIGHT + HEADER_GAP;
    toolkit_rectangle_t area = { section->x, y, section->width, bottom - y };
    toolkit_region(canvas, &(toolkit_region_t){ area, 0, &start->scroll, 0 });
    float content = 0;
    char letter = 0;
    for (int index = 0; index < taskbar->applications.count; index++) {
        char first = (char)(taskbar->applications.entries[index].name[0] & ~0x20);
        if (first != letter) { letter = first; content += LETTER_HEIGHT; }
        content += LIST_ROW_HEIGHT;
    }
    float limit = content > area.height ? content - area.height : 0;
    start->scroll = start->scroll < 0 ? 0 : start->scroll > limit ? limit : start->scroll;
    toolkit_clip_t saved = toolkit_clip_narrow(canvas, &area);
    float row_y = y - start->scroll;
    letter = 0;
    for (int index = 0; index < taskbar->applications.count; index++) {
        const application_t *application = &taskbar->applications.entries[index];
        char first = (char)(application->name[0] & ~0x20);
        if (first != letter) {
            letter = first;
            char text[2] = { letter, 0 };
            toolkit_draw_text(canvas, &(toolkit_text_t){ text, section->x + ITEM_PADDING, row_y + (LETTER_HEIGHT - toolkit_text_line_height(canvas, HEADER_TEXT_SIZE)) / 2,
                                                         HEADER_TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_ACCENT, 0 });
            row_y += LETTER_HEIGHT;
        }
        if (row_y + LIST_ROW_HEIGHT > area.y && row_y < area.y + area.height)
            list_row_draw(canvas, taskbar, application, &(toolkit_rectangle_t){ section->x, row_y, section->width, LIST_ROW_HEIGHT });
        row_y += LIST_ROW_HEIGHT;
    }
    toolkit_clip_restore(canvas, &saved);
}

/* The first program whose name or keywords hold the search, for Enter. */
static const application_t *search_best(taskbar_t *taskbar) {
    for (int index = 0; index < taskbar->applications.count; index++)
        if (application_matches(&taskbar->applications.entries[index], taskbar->start.search)) return &taskbar->applications.entries[index];
    return NULL;
}

static void search_results_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar, const toolkit_rectangle_t *section, float y, float bottom) {
    start_menu_t *start = &taskbar->start;
    header_text(canvas, "Apps", section->x, y);
    y += HEADER_HEIGHT + HEADER_GAP;
    int found = 0;
    for (int index = 0; index < taskbar->applications.count && y + LIST_ROW_HEIGHT <= bottom; index++) {
        const application_t *application = &taskbar->applications.entries[index];
        if (!application_matches(application, start->search)) continue;
        list_row_draw(canvas, taskbar, application, &(toolkit_rectangle_t){ section->x, y, section->width, LIST_ROW_HEIGHT });
        y += LIST_ROW_HEIGHT;
        found++;
    }
    for (int index = 0; index < start->recent_count && y + RECENT_HEIGHT <= bottom; index++) {
        if (!strcasestr(base_name(start->recent[index].path), start->search)) continue;
        recent_item_draw(canvas, taskbar, &start->recent[index], &(toolkit_rectangle_t){ section->x, y, section->width, RECENT_HEIGHT });
        y += RECENT_HEIGHT;
        found++;
    }
    if (!found)
        toolkit_draw_text(canvas, &(toolkit_text_t){ "Nothing found. Check the spelling or try another word.", section->x, y, LIST_TEXT_SIZE,
                                                     TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, section->width });
}

/* ── Footer and power ──────────────────────────────────────────────────── */

static void avatar_draw(toolkit_canvas_t *canvas, const session_user_t *user, const toolkit_rectangle_t *area) {
    toolkit_gradient_stop_t stops[] = { { 0, TOOLKIT_COLOR_ACCENT }, { 1, 0xFF8C52FFu } };
    toolkit_gradient_t gradient = { *area, 0, 0, 0, 1, 1, 0, 0, stops, 2 };
    toolkit_draw_box(canvas, &(toolkit_box_t){ *area, area->width / 2, 0, &gradient, 0, 0 });
    toolkit_text_t initials = { user->initials, 0, 0, AVATAR_TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    initials.x = area->x + (area->width - toolkit_text_width(canvas, &initials)) / 2;
    initials.y = area->y + (area->height - toolkit_text_line_height(canvas, AVATAR_TEXT_SIZE)) / 2;
    toolkit_draw_text(canvas, &initials);
}

static void power_act(int choice) {
    static const char *const names[] = { "sleep", "shut down", "restart" };
    printf("[shell] power: %s\n", names[choice]);
    fflush(stdout);
    sync();
    if (choice == 1) { reboot(RB_POWER_OFF); return; }
    if (choice == 2) { reboot(RB_AUTOBOOT); return; }
    FILE *state = fopen(POWER_STATE_FILE, "we");
    if (!state) return;
    fputs("mem", state);
    fclose(state);
}

static void power_menu_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar, const toolkit_rectangle_t *button) {
    static const struct { const char *icon, *label; } choices[] = {
        { "ic_fluent_weather_moon_20_regular", "Sleep" }, { "ic_fluent_power_20_regular", "Shut down" }, { "ic_fluent_arrow_clockwise_20_regular", "Restart" },
    };
    int count = (int)(sizeof(choices) / sizeof(choices[0]));
    toolkit_rectangle_t menu = { button->x + button->width - POWER_MENU_WIDTH, button->y - POWER_MENU_GAP - count * POWER_ROW_HEIGHT - 2 * POWER_MENU_GAP,
                                 POWER_MENU_WIDTH, count * POWER_ROW_HEIGHT + 2 * POWER_MENU_GAP };
    toolkit_draw_box(canvas, &(toolkit_box_t){ menu, MENU_RADIUS, MENU_FILL, NULL, TOOLKIT_COLOR_STROKE_CONTROL, 1 });
    for (int index = 0; index < count; index++) {
        toolkit_rectangle_t row = { menu.x + POWER_MENU_GAP, menu.y + POWER_MENU_GAP + index * POWER_ROW_HEIGHT, menu.width - 2 * POWER_MENU_GAP, POWER_ROW_HEIGHT };
        uint32_t state = item(canvas, &row, choices[index].label);
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ choices[index].icon, { row.x + ITEM_PADDING, row.y + (row.height - POWER_ICON_SMALL) / 2, POWER_ICON_SMALL, POWER_ICON_SMALL },
                                                     TOOLKIT_COLOR_TEXT_PRIMARY });
        toolkit_draw_text(canvas, &(toolkit_text_t){ choices[index].label, row.x + 2 * ITEM_PADDING + POWER_ICON_SMALL,
                                                     row.y + (row.height - toolkit_text_line_height(canvas, LIST_TEXT_SIZE)) / 2, LIST_TEXT_SIZE,
                                                     TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
        if (state & TOOLKIT_ACTIVATED) { taskbar->start.power_open = 0; power_act(index); }
    }
}

/* Returns the power button's area. */
static toolkit_rectangle_t footer_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar, const toolkit_rectangle_t *menu) {
    toolkit_rectangle_t footer = { menu->x, menu->y + menu->height - FOOTER_HEIGHT, menu->width, FOOTER_HEIGHT };
    toolkit_clip_t saved = toolkit_clip_narrow(canvas, &footer);
    toolkit_draw_box(canvas, &(toolkit_box_t){ { footer.x, footer.y, footer.width, footer.height + MENU_RADIUS }, MENU_RADIUS, FOOTER_FILL, NULL, 0, 0 });
    toolkit_clip_restore(canvas, &saved);
    toolkit_draw_box(canvas, &(toolkit_box_t){ { footer.x, footer.y, footer.width, 1 }, 0, TOOLKIT_COLOR_STROKE_SUBTLE, NULL, 0, 0 });
    float centre = footer.y + FOOTER_HEIGHT / 2, x = footer.x + SECTION_SIDE;
    avatar_draw(canvas, &taskbar->user, &(toolkit_rectangle_t){ x, centre - AVATAR_SIZE / 2, AVATAR_SIZE, AVATAR_SIZE });
    x += AVATAR_SIZE + ITEM_PADDING;
    toolkit_rectangle_t power = { footer.x + footer.width - SECTION_SIDE - POWER_SIZE, centre - POWER_SIZE / 2, POWER_SIZE, POWER_SIZE };
    toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ taskbar->user.full_name, x, centre - toolkit_text_line_height(canvas, USER_TEXT_SIZE) / 2, USER_TEXT_SIZE,
                                                         TOOLKIT_WEIGHT_MEDIUM, TOOLKIT_COLOR_TEXT_PRIMARY, power.x - ITEM_PADDING - x });
    uint32_t state = item(canvas, &power, "Power");
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_power_24_regular", { power.x + (POWER_SIZE - POWER_ICON_SIZE) / 2, power.y + (POWER_SIZE - POWER_ICON_SIZE) / 2,
                                                                                  POWER_ICON_SIZE, POWER_ICON_SIZE }, TOOLKIT_COLOR_TEXT_PRIMARY });
    if (state & TOOLKIT_ACTIVATED) taskbar->start.power_open = !taskbar->start.power_open;
    return power;
}

/* ── The menu ──────────────────────────────────────────────────────────── */

static toolkit_rectangle_t menu_area(const toolkit_canvas_t *canvas) {
    float width = toolkit_canvas_width(canvas), height = toolkit_canvas_height(canvas);
    float menu_width = width - 2 * MENU_SCREEN_MARGIN < MENU_WIDTH ? width - 2 * MENU_SCREEN_MARGIN : MENU_WIDTH;
    float space = height - TASKBAR_HEIGHT - 2 * MENU_SCREEN_MARGIN, menu_height = space < MENU_HEIGHT ? space : MENU_HEIGHT;
    return (toolkit_rectangle_t){ (width - menu_width) / 2, height - TASKBAR_HEIGHT - MENU_SCREEN_MARGIN - menu_height, menu_width, menu_height };
}

static void search_field_draw(toolkit_canvas_t *canvas, start_menu_t *start, const toolkit_rectangle_t *menu) {
    toolkit_rectangle_t field = { menu->x + SEARCH_SIDE, menu->y + SEARCH_TOP, menu->width - 2 * SEARCH_SIDE, SEARCH_HEIGHT };
    if (start->fresh) { toolkit_focus_reset(canvas); toolkit_focus_next(canvas); start->fresh = 0; }
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Search for apps and documents" });
    if (toolkit_text_field(canvas, &(toolkit_text_field_t){ field, start->search, sizeof(start->search), "Search for apps, settings, and documents",
                                                            "ic_fluent_search_20_regular", 0 }))
        start->scroll = 0;
}

void start_menu_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar) {
    start_menu_t *start = &taskbar->start;
    float height = toolkit_canvas_height(canvas), width = toolkit_canvas_width(canvas);
    if (!start->open || height <= TASKBAR_HEIGHT + MENU_SCREEN_MARGIN) return;
    toolkit_rectangle_t outside = { 0, 0, width, height - TASKBAR_HEIGHT };
    if (toolkit_region(canvas, &(toolkit_region_t){ outside, 0, NULL, 0 }) & TOOLKIT_ACTIVATED) { start_menu_close(taskbar); return; }
    toolkit_rectangle_t menu = menu_area(canvas);
    toolkit_region(canvas, &(toolkit_region_t){ menu, 0, NULL, 0 });
    toolkit_draw_box(canvas, &(toolkit_box_t){ menu, MENU_RADIUS, MENU_FILL, NULL, TOOLKIT_COLOR_STROKE_CONTROL, 1 });
    search_field_draw(canvas, start, &menu);
    toolkit_rectangle_t section = { menu.x + SECTION_SIDE, 0, menu.width - 2 * SECTION_SIDE, 0 };
    float top = menu.y + SEARCH_TOP + SEARCH_HEIGHT + SECTION_TOP, bottom = menu.y + menu.height - FOOTER_HEIGHT - SECTION_TOP;
    if (start->search[0]) search_results_draw(canvas, taskbar, &section, top, bottom);
    else if (start->view == START_VIEW_ALL) all_apps_draw(canvas, taskbar, &section, top, bottom);
    else recommended_draw(canvas, taskbar, &section, pinned_draw(canvas, taskbar, &section, top, bottom) + SECTION_TOP, bottom);
    toolkit_rectangle_t power = footer_draw(canvas, taskbar, &menu);
    if (start->menu.open) { program_menu_draw(canvas, taskbar); return; }
    if (!start->power_open) return;
    if (toolkit_region(canvas, &(toolkit_region_t){ menu, 0, NULL, 0 }) & TOOLKIT_ACTIVATED) start->power_open = 0;
    power_menu_draw(canvas, taskbar, &power);
}

int start_menu_key(taskbar_t *taskbar, const toolkit_key_t *key) {
    start_menu_t *start = &taskbar->start;
    if (key->keysym == XKB_KEY_Super_L || key->keysym == XKB_KEY_Super_R) { start_menu_toggle(taskbar); return 1; }
    if (!start->open) return 0;
    if (toolkit_menu_key(&start->menu, key)) return 1;
    if (key->keysym == XKB_KEY_Escape) {
        if (start->power_open) start->power_open = 0;
        else if (start->search[0]) start->search[0] = 0;
        else start_menu_close(taskbar);
        return 1;
    }
    if ((key->keysym == XKB_KEY_Return || key->keysym == XKB_KEY_KP_Enter) && start->search[0]) {
        const application_t *best = search_best(taskbar);
        if (best) launch(taskbar, best, NULL);
        return 1;
    }
    return 0;
}
