/* distribution/desktop/setup_wizard/apps/page_apps.c — page 11: the apps the first start installs (docs/design/setup-apps-mockup.png). */
#include "setup_wizard.h"
#include "apps.h"
#include <stdio.h>

#define COLUMNS              3
#define GRID_GAP             14.0f
#define CARD_PADDING         18.0f
#define CARD_RADIUS          10.0f
#define CARD_MINIMUM_HEIGHT  128.0f
#define CARD_ICON_SIZE       44.0f
#define CARD_GAP             14.0f
#define CHECKBOX_SIZE        22.0f
#define TITLE_SIZE           16.0f
#define DESCRIPTION_SIZE     13.5f
#define DESCRIPTION_TOP      3.0f
#define DESCRIPTION_BOTTOM   10.0f
#define META_SIZE            12.8f
#define META_GAP             10.0f
#define LOCK_ICON_SIZE       14.0f
#define LOCK_GAP             6.0f
#define STORE_ICON_SIZE      36.0f
#define STORE_TEXT_SIZE      15.0f
#define SUMMARY_TOP          18.0f
#define SUMMARY_PADDING_X    20.0f
#define SUMMARY_PADDING_Y    16.0f
#define SUMMARY_GAP          18.0f
#define SUMMARY_ICON_SIZE    26.0f
#define SUMMARY_TITLE_SIZE   22.0f
#define SUMMARY_DETAIL_SIZE  14.0f
#define PART_TEXT_SIZE       15.0f
#define PART_DOT_SIZE        10.0f
#define PART_DOT_GAP         8.0f
#define PART_GAP             16.0f
#define MEGABYTE             1000000ull
#define TEXT_CAPACITY        96
#define TILE_COUNT           6             /* four apps, the Game Layer and "More in Store" */
#define STORE_TILE           (TILE_COUNT - 1)
#define GAME_LAYER_TILE      (TILE_COUNT - 2)

/* One card of the grid: an app of the catalogue, or the Game Layer, which is part of the system. */
typedef struct {
    const char        *icon, *title, *description;
    setup_pill_style_t runs_on;
    const char        *pill;
    char               meta[TEXT_CAPACITY];   /* "112 MB" or "Always on" */
    int                app;                   /* index into setup_apps, -1: the Game Layer */
} tile_t;

static tile_t tile_of(int index) {
    tile_t tile = { "ic_fluent_toolbox_32_color", "Ocarina Game Layer", "Runs Windows games and apps (Wine, DXVK). Part of the system",
                    SETUP_PILL_NATIVE, "Native", "Always on", -1 };
    if (index == GAME_LAYER_TILE) return tile;
    const setup_app_t *app = &setup_apps[index];
    tile = (tile_t){ app->icon, app->name, app->description, SETUP_PILL_LINUX, "Linux", "", index };
    setup_size_format(app->download_megabytes * MEGABYTE, tile.meta, sizeof(tile.meta));
    return tile;
}

static float text_width(const toolkit_rectangle_t *card) {
    return card->width - 2 * CARD_PADDING - CARD_ICON_SIZE - 2 * CARD_GAP - CHECKBOX_SIZE;
}

static toolkit_text_t description_text(const tile_t *tile, float x, float width) {
    return (toolkit_text_t){ tile->description, x, 0, DESCRIPTION_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, width };
}

static float tile_height(toolkit_canvas_t *canvas, const tile_t *tile, float width) {
    toolkit_text_t description = description_text(tile, 0, width);
    toolkit_text_t title = { tile->title, 0, 0, TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, 0, width };
    float content = toolkit_text_height(canvas, &title) + DESCRIPTION_TOP + toolkit_text_height(canvas, &description) + DESCRIPTION_BOTTOM +
                    setup_pill_height(canvas);
    return content + 2 * CARD_PADDING > CARD_MINIMUM_HEIGHT ? content + 2 * CARD_PADDING : CARD_MINIMUM_HEIGHT;
}

/* The pill, then the size, or the lock and "Always on" for the Game Layer. */
static void meta_draw(toolkit_canvas_t *canvas, const tile_t *tile, float x, float y) {
    float pill_height = setup_pill_height(canvas), line = toolkit_text_line_height(canvas, META_SIZE);
    setup_pill_t pill = { tile->pill, x, y, tile->runs_on };
    setup_pill_draw(canvas, &pill);
    x += setup_pill_width(canvas, &pill) + META_GAP;
    if (tile->app < 0) {
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_lock_closed_16_regular", { x, y + (pill_height - LOCK_ICON_SIZE) / 2, LOCK_ICON_SIZE, LOCK_ICON_SIZE },
                                                     TOOLKIT_COLOR_TEXT_SECONDARY });
        x += LOCK_ICON_SIZE + LOCK_GAP;
    }
    toolkit_draw_text(canvas, &(toolkit_text_t){ tile->meta, x, y + (pill_height - line) / 2, META_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 });
}

static void tile_content(toolkit_canvas_t *canvas, const tile_t *tile, const toolkit_rectangle_t *card, int ticked) {
    float x = card->x + CARD_PADDING, y = card->y + CARD_PADDING, width = text_width(card);
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ tile->icon, { x, y, CARD_ICON_SIZE, CARD_ICON_SIZE }, 0 });
    x += CARD_ICON_SIZE + CARD_GAP;
    y += toolkit_draw_text(canvas, &(toolkit_text_t){ tile->title, x, y, TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, width }) + DESCRIPTION_TOP;
    toolkit_text_t description = description_text(tile, x, width);
    description.y = y;
    y += toolkit_draw_text(canvas, &description) + DESCRIPTION_BOTTOM;
    meta_draw(canvas, tile, x, y);
    toolkit_rectangle_t box = { card->x + card->width - CARD_PADDING - CHECKBOX_SIZE, card->y + CARD_PADDING, CHECKBOX_SIZE, CHECKBOX_SIZE };
    toolkit_draw_checkbox(canvas, &(toolkit_mark_t){ box, ticked, tile->app < 0 });
}

static void tile_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const tile_t *tile, const toolkit_rectangle_t *card) {
    int locked = tile->app < 0, ticked = locked || ((wizard->answers.apps >> tile->app) & 1u);
    uint32_t state = toolkit_card(canvas, &(toolkit_card_t){ *card, TOOLKIT_CARD_TICK, ticked, 0, CARD_RADIUS, locked ? TOOLKIT_CARD_STATIC : 0 });
    if (state & TOOLKIT_ACTIVATED) wizard->answers.apps ^= 1u << tile->app;
    tile_content(canvas, tile, card, ticked);
}

/* "More in Store": a quiet card that only points to where more apps come from. */
static void store_draw(toolkit_canvas_t *canvas, const toolkit_rectangle_t *card) {
    toolkit_card(canvas, &(toolkit_card_t){ *card, TOOLKIT_CARD_TICK, 0, 0, CARD_RADIUS, TOOLKIT_CARD_QUIET | TOOLKIT_CARD_STATIC });
    toolkit_text_t title = { "More in Store", 0, 0, TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    toolkit_text_t detail = { "Games, office, creative apps", 0, 0, STORE_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
    float title_width = toolkit_text_width(canvas, &title), detail_width = toolkit_text_width(canvas, &detail);
    float text_block = title_width > detail_width ? title_width : detail_width;
    float x = card->x + (card->width - STORE_ICON_SIZE - CARD_GAP - text_block) / 2, middle = card->y + card->height / 2;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_building_store_24_color", { x, middle - STORE_ICON_SIZE / 2, STORE_ICON_SIZE, STORE_ICON_SIZE }, 0 });
    float lines = toolkit_text_line_height(canvas, TITLE_SIZE) + toolkit_text_line_height(canvas, STORE_TEXT_SIZE);
    title.x = detail.x = x + STORE_ICON_SIZE + CARD_GAP;
    title.y = middle - lines / 2;
    detail.y = title.y + toolkit_text_line_height(canvas, TITLE_SIZE);
    toolkit_draw_text(canvas, &title);
    toolkit_draw_text(canvas, &detail);
}

/* Lays the six cards out in rows of three, each row as tall as its tallest card; returns the grid's height. */
static float grid_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const toolkit_rectangle_t *body) {
    float width = (body->width - (COLUMNS - 1) * GRID_GAP) / COLUMNS, y = body->y;
    tile_t tiles[STORE_TILE];
    for (int index = 0; index < STORE_TILE; index++) tiles[index] = tile_of(index);
    for (int row = 0; row * COLUMNS < TILE_COUNT; row++) {
        float height = 0;
        for (int index = row * COLUMNS; index < (row + 1) * COLUMNS && index < STORE_TILE; index++) {
            float tile = tile_height(canvas, &tiles[index], text_width(&(toolkit_rectangle_t){ 0, 0, width, 0 }));
            if (tile > height) height = tile;
        }
        for (int column = 0; column < COLUMNS && row * COLUMNS + column < TILE_COUNT; column++) {
            int index = row * COLUMNS + column;
            toolkit_rectangle_t card = { body->x + column * (width + GRID_GAP), y, width, height };
            if (index == STORE_TILE) store_draw(canvas, &card);
            else tile_draw(canvas, wizard, &tiles[index], &card);
        }
        y += height + GRID_GAP;
    }
    return y - GRID_GAP - body->y;
}

/* The coloured dots and sizes of the chosen apps, right-aligned; returns the width they took. */
static float parts_draw(toolkit_canvas_t *canvas, unsigned apps, float right, float middle) {
    float x = right, line = toolkit_text_line_height(canvas, PART_TEXT_SIZE);
    for (int index = setup_app_count - 1; index >= 0; index--) {
        if (!((apps >> index) & 1u)) continue;
        char size[SETUP_SIZE_TEXT_CAPACITY], label[TEXT_CAPACITY];
        setup_size_format(setup_apps[index].download_megabytes * MEGABYTE, size, sizeof(size));
        snprintf(label, sizeof(label), "%s %s", setup_apps[index].short_name, size);
        toolkit_text_t text = { label, 0, middle - line / 2, PART_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
        text.x = x - toolkit_text_width(canvas, &text);
        toolkit_draw_text(canvas, &text);
        x = text.x - PART_DOT_GAP - PART_DOT_SIZE;
        toolkit_draw_box(canvas, &(toolkit_box_t){ { x, middle - PART_DOT_SIZE / 2, PART_DOT_SIZE, PART_DOT_SIZE }, PART_DOT_SIZE / 2, setup_apps[index].color, NULL, 0, 0 });
        x -= PART_GAP;
    }
    return right - x;
}

static void download_texts(unsigned apps, char *title, char *detail) {
    int count = setup_apps_count(apps);
    if (count == 0) {
        snprintf(title, TEXT_CAPACITY, "Nothing to download");
        snprintf(detail, TEXT_CAPACITY, "Add apps later in Store");
        return;
    }
    char download[SETUP_SIZE_TEXT_CAPACITY], disk[SETUP_SIZE_TEXT_CAPACITY];
    setup_size_format(setup_apps_download_megabytes(apps) * MEGABYTE, download, sizeof(download));
    setup_size_format(setup_apps_disk_megabytes(apps) * MEGABYTE, disk, sizeof(disk));
    snprintf(title, TEXT_CAPACITY, "Download %s", download);
    snprintf(detail, TEXT_CAPACITY, "%d app%s · installed at the first start · %s on disk", count, count == 1 ? "" : "s", disk);
}

static void download_summary_draw(toolkit_canvas_t *canvas, unsigned apps, const toolkit_rectangle_t *area) {
    char title[TEXT_CAPACITY], detail[TEXT_CAPACITY];
    download_texts(apps, title, detail);
    float title_line = toolkit_text_line_height(canvas, SUMMARY_TITLE_SIZE), detail_line = toolkit_text_line_height(canvas, SUMMARY_DETAIL_SIZE);
    toolkit_rectangle_t box = { area->x, area->y, area->width, title_line + detail_line + 2 * SUMMARY_PADDING_Y };
    toolkit_draw_box(canvas, &(toolkit_box_t){ box, CARD_RADIUS, TOOLKIT_COLOR_CARD, NULL, TOOLKIT_COLOR_STROKE_SUBTLE, 1 });
    float x = box.x + SUMMARY_PADDING_X, middle = box.y + box.height / 2;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_arrow_download_20_regular", { x, middle - SUMMARY_ICON_SIZE / 2, SUMMARY_ICON_SIZE, SUMMARY_ICON_SIZE },
                                                 TOOLKIT_COLOR_TEXT_PRIMARY });
    x += SUMMARY_ICON_SIZE + SUMMARY_GAP;
    float parts = parts_draw(canvas, apps, box.x + box.width - SUMMARY_PADDING_X, middle);
    float width = box.x + box.width - SUMMARY_PADDING_X - parts - SUMMARY_GAP - x;
    toolkit_draw_text(canvas, &(toolkit_text_t){ title, x, box.y + SUMMARY_PADDING_Y, SUMMARY_TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
    toolkit_draw_text(canvas, &(toolkit_text_t){ detail, x, box.y + SUMMARY_PADDING_Y + title_line, SUMMARY_DETAIL_SIZE, TOOLKIT_WEIGHT_REGULAR,
                                                 TOOLKIT_COLOR_TEXT_SECONDARY, width });
}

static void apps_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout) {
    const toolkit_rectangle_t *body = &layout->body;
    float grid = grid_draw(canvas, wizard, body);
    download_summary_draw(canvas, wizard->answers.apps, &(toolkit_rectangle_t){ body->x, body->y + grid + SUMMARY_TOP, body->width, 0 });
}

const setup_page_t setup_page_apps = {
    .title = "Install your essentials",
    .lead = "Tick the apps you want. They install the first time OcarinaOs starts. Find more later in Store.",
    .draw = apps_draw,
};
