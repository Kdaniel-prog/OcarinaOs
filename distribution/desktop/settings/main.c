/* distribution/desktop/settings/main.c — ocarina-settings [display | network | date-time | keyboard | accessibility | about] (docs/desktop/settings.md). */
#include "settings/settings.h"
#include "settings_pages/settings_pages.h"
#include <stdio.h>
#include <string.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define NAVIGATION_WIDTH   320.0f
#define PANE_PADDING       16.0f
#define AVATAR_SIZE        60.0f
#define USER_HEIGHT        92.0f
#define SEARCH_HEIGHT      38.0f
#define ITEM_HEIGHT        46.0f
#define ITEM_ICON_SIZE     20.0f
#define ITEM_TEXT_SIZE     14.0f
#define PAGE_PADDING       32.0f
#define TITLE_HEIGHT       64.0f
#define FRAME_FILL         0xFF202020u
#define ERROR_COLOR        0xFFFF99A4u

_Static_assert(PAGE_COUNT == SETTINGS_PAGE_COUNT, "the shared page table follows settings_page_t");

static void (*const page_draws[PAGE_COUNT])(page_t *page) = {
    display_page_draw, network_page_draw, time_language_page_draw, accessibility_page_draw, about_page_draw,
};

static void user_card_draw(toolkit_canvas_t *canvas, const settings_t *settings, float y) {
    toolkit_rectangle_t avatar = { PANE_PADDING + 8, y + (USER_HEIGHT - AVATAR_SIZE) / 2, AVATAR_SIZE, AVATAR_SIZE };
    toolkit_gradient_stop_t stops[] = { { 0, TOOLKIT_COLOR_ACCENT }, { 1, 0xFF8C52FFu } };
    toolkit_gradient_t gradient = { avatar, 0, 0, 0, 1, 1, 0, 0, stops, 2 };
    toolkit_draw_box(canvas, &(toolkit_box_t){ avatar, AVATAR_SIZE / 2, 0, &gradient, 0, 0 });
    toolkit_text_t initials = { settings->user.initials, 0, 0, 22, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    initials.x = avatar.x + (AVATAR_SIZE - toolkit_text_width(canvas, &initials)) / 2;
    initials.y = avatar.y + (AVATAR_SIZE - toolkit_text_line_height(canvas, 22)) / 2;
    toolkit_draw_text(canvas, &initials);
    float x = avatar.x + AVATAR_SIZE + PANE_PADDING, width = NAVIGATION_WIDTH - x - PANE_PADDING, centre = y + USER_HEIGHT / 2;
    toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ settings->user.full_name, x, centre - toolkit_text_line_height(canvas, 15), 15, TOOLKIT_WEIGHT_SEMIBOLD,
                                                         TOOLKIT_COLOR_TEXT_PRIMARY, width });
    toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ settings->user.user_name[0] ? "Local account" : "Live system", x, centre, ROW_DETAIL_SIZE,
                                                         TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, width });
}

static void page_open(settings_t *settings, settings_page_t page) {
    settings->page = page;
    settings->scroll = 0;
    settings->status[0] = 0;
    toolkit_window_set_title(settings->window, settings_pages[page].title);
}

static void navigation_draw(toolkit_canvas_t *canvas, settings_t *settings, float top, float height) {
    user_card_draw(canvas, settings, top);
    float y = top + USER_HEIGHT;
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Find a setting" });
    toolkit_text_field(canvas, &(toolkit_text_field_t){ { PANE_PADDING, y, NAVIGATION_WIDTH - 2 * PANE_PADDING, SEARCH_HEIGHT }, settings->search, sizeof(settings->search),
                                                        "Find a setting", "ic_fluent_search_20_regular", 0 });
    y += SEARCH_HEIGHT + PANE_PADDING;
    toolkit_rectangle_t list = { 0, y, NAVIGATION_WIDTH, top + height - y };
    toolkit_clip_t saved = toolkit_clip_narrow(canvas, &list);
    for (int index = 0; index < PAGE_COUNT; index++) {
        if (!settings_page_matches(&settings_pages[index], settings->search)) continue;
        toolkit_rectangle_t row = { PANE_PADDING, y, NAVIGATION_WIDTH - 2 * PANE_PADDING, ITEM_HEIGHT };
        int current = settings->page == (settings_page_t)index;
        toolkit_next(canvas, &(toolkit_next_t){ settings_pages[index].title, 0, TOOLKIT_ROLE_LIST_ITEM });
        uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ row, TOOLKIT_REGION_FOCUSABLE, NULL, 0 });
        toolkit_color_t fill = current ? TOOLKIT_COLOR_CONTROL_HOVER : (state & TOOLKIT_HOVERED) ? TOOLKIT_COLOR_CONTROL : 0;
        if (fill) toolkit_draw_box(canvas, &(toolkit_box_t){ row, 4, fill, NULL, 0, 0 });
        float centre = row.y + ITEM_HEIGHT / 2;
        if (current) toolkit_draw_box(canvas, &(toolkit_box_t){ { row.x, centre - 8, 3, 16 }, 1.5f, TOOLKIT_COLOR_ACCENT, NULL, 0, 0 });
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ settings_pages[index].icon, { row.x + 16, centre - ITEM_ICON_SIZE / 2, ITEM_ICON_SIZE, ITEM_ICON_SIZE }, TOOLKIT_COLOR_TEXT_PRIMARY });
        toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ settings_pages[index].title, row.x + 52, centre - toolkit_text_line_height(canvas, ITEM_TEXT_SIZE) / 2, ITEM_TEXT_SIZE,
                                                             TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, row.width - 60 });
        if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, &row, 4);
        if (state & TOOLKIT_ACTIVATED) page_open(settings, (settings_page_t)index);
        y += ITEM_HEIGHT + 2;
    }
    toolkit_clip_restore(canvas, &saved);
}

static void settings_draw(toolkit_canvas_t *canvas, void *context) {
    settings_t *settings = context;
    static float content_height;
    float width = toolkit_canvas_width(canvas), height = toolkit_canvas_height(canvas);
    toolkit_draw_box(canvas, &(toolkit_box_t){ { 0, 0, width, height }, 0, FRAME_FILL, NULL, 0, 0 });
    float top = toolkit_title_bar(canvas, &(toolkit_title_bar_t){ "Settings", "ic_fluent_settings_24_regular" });
    navigation_draw(canvas, settings, top, height - top);
    float x = NAVIGATION_WIDTH + PAGE_PADDING / 2, page_width = width - x - PAGE_PADDING;
    toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ settings_pages[settings->page].title, x, top + 12, PAGE_TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, page_width });
    if (settings->status[0])
        toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ settings->status, x, top + TITLE_HEIGHT - 18, ROW_DETAIL_SIZE, TOOLKIT_WEIGHT_REGULAR, ERROR_COLOR, page_width });
    toolkit_rectangle_t area = { NAVIGATION_WIDTH, top + TITLE_HEIGHT, width - NAVIGATION_WIDTH, height - top - TITLE_HEIGHT };
    toolkit_region(canvas, &(toolkit_region_t){ area, 0, &settings->scroll, 0 });
    float limit = content_height > area.height ? content_height - area.height : 0;
    settings->scroll = settings->scroll < 0 ? 0 : settings->scroll > limit ? limit : settings->scroll;
    toolkit_clip_t saved = toolkit_clip_narrow(canvas, &area);
    page_t page = { canvas, settings, x, page_width, area.y - settings->scroll };
    page_draws[settings->page](&page);
    content_height = page.y + settings->scroll - area.y + PAGE_PADDING;
    toolkit_clip_restore(canvas, &saved);
}

static int settings_key(const toolkit_key_t *key, void *context) {
    settings_t *settings = context;
    if ((key->keysym != XKB_KEY_Return && key->keysym != XKB_KEY_KP_Enter) || !settings->search[0]) return 0;
    for (int index = 0; index < PAGE_COUNT; index++)
        if (settings_page_matches(&settings_pages[index], settings->search)) { page_open(settings, (settings_page_t)index); settings->search[0] = 0; return 1; }
    return 0;
}

int main(int argc, char **argv) {
    static settings_t settings;
    session_user_read(&settings.user);
    settings_load(&settings);
    settings.window = toolkit_window_create(&(toolkit_window_options_t){
        .title = "Settings", .handlers = { settings_draw, settings_key, &settings }, .app_id = "ocarina-settings" });
    if (!settings.window) {
        fprintf(stderr, "[settings] no Wayland compositor\n");
        return 1;
    }
    toolkit_window_follow_accessibility(settings.window);
    settings_page_t page = PAGE_DISPLAY;
    const char *argument = argc > 1 ? argv[1] : "display";
    for (int index = 0; index < PAGE_COUNT; index++)
        if (strcmp(argument, settings_pages[index].argument) == 0) page = (settings_page_t)index;
    if (strcmp(argument, "keyboard") == 0) page = PAGE_TIME_LANGUAGE;
    page_open(&settings, page);
    printf("[settings] showing %s\n", settings_pages[page].argument);
    fflush(stdout);
    return toolkit_window_run(settings.window);
}
