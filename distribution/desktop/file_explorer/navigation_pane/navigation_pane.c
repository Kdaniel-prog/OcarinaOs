/* distribution/desktop/file_explorer/navigation_pane/navigation_pane.c — Home, the standard folders, the drives, This PC and the Recycle Bin. */
#include "file_explorer/file_explorer.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define PANE_PADDING      8.0f
#define ITEM_HEIGHT       40.0f
#define ITEM_ICON_SIZE    20.0f
#define ITEM_TEXT_SIZE    14.0f
#define ITEM_INSET        16.0f
#define ACCENT_WIDTH      3.0f
#define ACCENT_HEIGHT     16.0f
#define SEPARATOR_SPACE   17.0f
#define USAGE_WIDTH       56.0f
#define USAGE_HEIGHT      4.0f
#define USAGE_TRACK       0x33FFFFFFu
#define USAGE_FULL        0xFFFF99A4u
#define USAGE_FULL_SHARE  0.9

static const struct { const char *folder, *icon; } standard_folders[] = {
    { "Desktop", "ic_fluent_desktop_20_regular" }, { "Downloads", "ic_fluent_arrow_download_20_regular" },
    { "Documents", "ic_fluent_document_20_regular" }, { "Pictures", "ic_fluent_image_20_regular" },
    { "Music", "ic_fluent_music_note_2_20_regular" }, { "Videos", "ic_fluent_video_20_regular" },
};

typedef struct {
    const char *icon, *label, *path;
    const listing_entry_t *drive;          /* NULL, or the drive whose fill bar is drawn */
} pane_item_t;

/* Returns 1 when the item was activated (the caller navigates and stops drawing). */
static int item_draw(toolkit_canvas_t *canvas, explorer_t *explorer, const pane_item_t *item, const toolkit_rectangle_t *row) {
    int current = strcmp(item->path, explorer->listing.path) == 0;
    toolkit_next(canvas, &(toolkit_next_t){ item->label, 0, TOOLKIT_ROLE_LIST_ITEM });
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ *row, TOOLKIT_REGION_FOCUSABLE, NULL, 0 });
    toolkit_color_t fill = current ? TOOLKIT_COLOR_CONTROL_HOVER : (state & (TOOLKIT_HOVERED | TOOLKIT_PRESSED)) ? ROW_HOVER_FILL : 0;
    if (fill) toolkit_draw_box(canvas, &(toolkit_box_t){ *row, CONTROL_RADIUS, fill, NULL, 0, 0 });
    float centre = row->y + row->height / 2;
    if (current)
        toolkit_draw_box(canvas, &(toolkit_box_t){ { row->x, centre - ACCENT_HEIGHT / 2, ACCENT_WIDTH, ACCENT_HEIGHT }, ACCENT_WIDTH / 2, TOOLKIT_COLOR_ACCENT, NULL, 0, 0 });
    float x = row->x + ITEM_INSET, right = row->x + row->width - ITEM_INSET / 2;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ item->icon, { x, centre - ITEM_ICON_SIZE / 2, ITEM_ICON_SIZE, ITEM_ICON_SIZE }, TOOLKIT_COLOR_TEXT_PRIMARY });
    x += ITEM_ICON_SIZE + ITEM_INSET * 0.75f;
    if (item->drive && item->drive->capacity) {
        double share = 1.0 - (double)item->drive->free_bytes / (double)item->drive->capacity;
        toolkit_rectangle_t track = { right - USAGE_WIDTH, centre - USAGE_HEIGHT / 2, USAGE_WIDTH, USAGE_HEIGHT };
        toolkit_draw_box(canvas, &(toolkit_box_t){ track, USAGE_HEIGHT / 2, USAGE_TRACK, NULL, 0, 0 });
        toolkit_draw_box(canvas, &(toolkit_box_t){ { track.x, track.y, track.width * (float)share, track.height }, USAGE_HEIGHT / 2,
                                                   share > USAGE_FULL_SHARE ? USAGE_FULL : TOOLKIT_COLOR_ACCENT, NULL, 0, 0 });
        right = track.x - ITEM_INSET / 2;
    }
    toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ item->label, x, centre - toolkit_text_line_height(canvas, ITEM_TEXT_SIZE) / 2, ITEM_TEXT_SIZE,
                                                         TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, right - x });
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, row, CONTROL_RADIUS);
    return (state & TOOLKIT_ACTIVATED) != 0;
}

static void separator_draw(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area, float *y) {
    toolkit_draw_box(canvas, &(toolkit_box_t){ { area->x + ITEM_INSET, *y + SEPARATOR_SPACE / 2, area->width - 2 * ITEM_INSET, 1 }, 0,
                                               TOOLKIT_COLOR_STROKE_SUBTLE, NULL, 0, 0 });
    *y += SEPARATOR_SPACE;
}

void navigation_pane_draw(toolkit_canvas_t *canvas, explorer_t *explorer, const toolkit_rectangle_t *area) {
    pane_item_t items[1 + sizeof(standard_folders) / sizeof(standard_folders[0]) + 2];
    char paths[sizeof(standard_folders) / sizeof(standard_folders[0])][SESSION_PATH_CAPACITY];
    int count = 0, folders_end, drives_count = explorer->drives.visible_count;
    items[count++] = (pane_item_t){ "ic_fluent_home_20_regular", "Home", explorer->user.home, NULL };
    for (size_t index = 0; index < sizeof(standard_folders) / sizeof(standard_folders[0]); index++) {
        session_home_path(&explorer->user, standard_folders[index].folder, paths[index], sizeof(paths[index]));
        if (access(paths[index], F_OK) == 0) items[count++] = (pane_item_t){ standard_folders[index].icon, standard_folders[index].folder, paths[index], NULL };
    }
    folders_end = count;
    float content = PANE_PADDING * 2 + (float)(count + drives_count + 2) * ITEM_HEIGHT + 3 * SEPARATOR_SPACE;
    float limit = content > area->height ? content - area->height : 0;
    toolkit_region(canvas, &(toolkit_region_t){ *area, 0, &explorer->navigation_scroll, 0 });
    explorer->navigation_scroll = explorer->navigation_scroll < 0 ? 0 : explorer->navigation_scroll > limit ? limit : explorer->navigation_scroll;
    toolkit_clip_t saved = toolkit_clip_narrow(canvas, area);
    float x = area->x + PANE_PADDING, width = area->width - 2 * PANE_PADDING, y = area->y + PANE_PADDING - explorer->navigation_scroll;
    const char *target = NULL;
    for (int index = 0; index < count && !target; index++) {
        if (index == 1) separator_draw(canvas, area, &y);
        if (item_draw(canvas, explorer, &items[index], &(toolkit_rectangle_t){ x, y, width, ITEM_HEIGHT })) target = items[index].path;
        y += ITEM_HEIGHT;
    }
    if (folders_end > 1) separator_draw(canvas, area, &y);
    for (int index = 0; index < drives_count && !target; index++, y += ITEM_HEIGHT) {
        const listing_entry_t *drive = &explorer->drives.entries[explorer->drives.visible[index]];
        pane_item_t item = { "ic_fluent_hard_drive_20_regular", drive->name, drive->path, drive };
        if (item_draw(canvas, explorer, &item, &(toolkit_rectangle_t){ x, y, width, ITEM_HEIGHT })) target = drive->path;
    }
    separator_draw(canvas, area, &y);
    const pane_item_t places[] = {
        { "ic_fluent_laptop_20_regular", "This PC", LISTING_COMPUTER, NULL }, { "ic_fluent_bin_recycle_20_regular", "Recycle Bin", LISTING_TRASH, NULL },
    };
    for (int index = 0; index < 2 && !target; index++, y += ITEM_HEIGHT)
        if (item_draw(canvas, explorer, &places[index], &(toolkit_rectangle_t){ x, y, width, ITEM_HEIGHT })) target = places[index].path;
    toolkit_clip_restore(canvas, &saved);
    if (!target) return;
    char path[LISTING_PATH_CAPACITY];
    snprintf(path, sizeof(path), "%s", target);   /* the drive list is read again on the way */
    explorer_navigate(explorer, path);
}
