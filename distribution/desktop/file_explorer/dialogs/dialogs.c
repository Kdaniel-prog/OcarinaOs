/* distribution/desktop/file_explorer/dialogs/dialogs.c — the delete-for-good and empty-bin questions, and Properties. */
#include "file_explorer/file_explorer.h"
#include <stdio.h>
#include <string.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define DIALOG_WIDTH       460.0f
#define DIALOG_PADDING     24.0f
#define DIALOG_RADIUS      8.0f
#define DIALOG_FILL        0xFF2B2B2Bu
#define DIALOG_SHADE       0x66000000u
#define TITLE_SIZE         20.0f
#define BODY_SIZE          14.0f
#define LABEL_WIDTH        130.0f
#define LINE_GAP           8.0f
#define BUTTON_WIDTH       120.0f
#define BUTTON_HEIGHT      36.0f
#define BUTTON_GAP         8.0f
#define FOOTER_FILL        0xFF202020u
#define PROPERTY_LIMIT     6

typedef struct {
    const char *label;
    char        value[LISTING_PATH_CAPACITY];
} property_t;

static explorer_dialog_t shown_dialog;     /* the dialog drawn last frame: a new one moves the keyboard to its safe button */
static int dialog_opened;

/* The card centred in the window; its height comes from the text it holds. */
static toolkit_rectangle_t card_draw(toolkit_canvas_t *canvas, float body_height) {
    float width = toolkit_canvas_width(canvas), height = toolkit_canvas_height(canvas);
    float card_width = DIALOG_WIDTH < width - 2 * DIALOG_PADDING ? DIALOG_WIDTH : width - 2 * DIALOG_PADDING;
    float card_height = DIALOG_PADDING * 3 + toolkit_text_line_height(canvas, TITLE_SIZE) + LINE_GAP + body_height + BUTTON_HEIGHT + DIALOG_PADDING;
    toolkit_rectangle_t card = { (width - card_width) / 2, (height - card_height) / 2, card_width, card_height };
    toolkit_modal_begin(canvas);
    toolkit_draw_box(canvas, &(toolkit_box_t){ { 0, 0, width, height }, 0, DIALOG_SHADE, NULL, 0, 0 });
    toolkit_region(canvas, &(toolkit_region_t){ card, 0, NULL, 0 });
    toolkit_draw_box(canvas, &(toolkit_box_t){ card, DIALOG_RADIUS, DIALOG_FILL, NULL, TOOLKIT_COLOR_STROKE_CONTROL, 1 });
    float footer = BUTTON_HEIGHT + 2 * DIALOG_PADDING;
    toolkit_clip_t saved = toolkit_clip_narrow(canvas, &(toolkit_rectangle_t){ card.x, card.y + card.height - footer, card.width, footer });
    toolkit_draw_box(canvas, &(toolkit_box_t){ { card.x + 1, card.y + card.height - footer - DIALOG_RADIUS, card.width - 2, footer + DIALOG_RADIUS - 1 }, DIALOG_RADIUS,
                                               FOOTER_FILL, NULL, 0, 0 });
    toolkit_clip_restore(canvas, &saved);
    return card;
}

static float title_draw(toolkit_canvas_t *canvas, const toolkit_rectangle_t *card, const char *title) {
    return toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ title, card->x + DIALOG_PADDING, card->y + DIALOG_PADDING, TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD,
                                                                TOOLKIT_COLOR_TEXT_PRIMARY, card->width - 2 * DIALOG_PADDING });
}

/* The right-aligned buttons: the first is the action (or NULL for Close alone); returns 1 for the action, 2 for the other, 0 for none. */
static int buttons_draw(toolkit_canvas_t *canvas, const toolkit_rectangle_t *card, const char *action, const char *other) {
    float y = card->y + card->height - DIALOG_PADDING - BUTTON_HEIGHT, x = card->x + card->width - DIALOG_PADDING - BUTTON_WIDTH;
    int result = 0;
    if (action) {
        if (toolkit_button(canvas, &(toolkit_button_t){ { x - BUTTON_WIDTH - BUTTON_GAP, y, BUTTON_WIDTH, BUTTON_HEIGHT }, action, NULL, TOOLKIT_BUTTON_DANGER, 0, 0, 0, 0 }))
            result = 1;
    }
    if (dialog_opened) toolkit_focus_next(canvas);   /* the harmless button takes the keyboard: Enter never deletes by accident */
    if (toolkit_button(canvas, &(toolkit_button_t){ { x, y, BUTTON_WIDTH, BUTTON_HEIGHT }, other, NULL, action ? TOOLKIT_BUTTON_STANDARD : TOOLKIT_BUTTON_ACCENT, 0, 0, 0, 0 }))
        result = 2;
    return result;
}

static void question_draw(toolkit_canvas_t *canvas, explorer_t *explorer, const char *title, const char *body) {
    toolkit_text_t text = { body, 0, 0, BODY_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, DIALOG_WIDTH - 2 * DIALOG_PADDING };
    toolkit_rectangle_t card = card_draw(canvas, toolkit_text_height(canvas, &text));
    float y = card.y + DIALOG_PADDING + title_draw(canvas, &card, title) + LINE_GAP;
    text.x = card.x + DIALOG_PADDING;
    text.y = y;
    text.maximum_width = card.width - 2 * DIALOG_PADDING;
    toolkit_draw_text(canvas, &text);
    int answer = buttons_draw(canvas, &card, "Delete", "Cancel");
    if (!answer) return;
    explorer_dialog_t dialog = explorer->dialog;
    explorer->dialog = DIALOG_NONE;
    if (answer != 1) return;
    if (dialog == DIALOG_EMPTY_TRASH) operations_empty_trash(explorer);
    else operations_delete_selected(explorer);
}

static int properties_collect(explorer_t *explorer, const listing_entry_t *entry, property_t *properties) {
    int count = 0;
    struct tm local;
    char date[32], clock[16];
    properties[count].label = "Type";
    snprintf(properties[count++].value, LISTING_PATH_CAPACITY, "%s", entry->type.name);
    if (explorer->listing.kind == LOCATION_COMPUTER) {
        size_text(entry->capacity, properties[count].value, LISTING_PATH_CAPACITY);
        properties[count++].label = "Capacity";
        size_text(entry->free_bytes, properties[count].value, LISTING_PATH_CAPACITY);
        properties[count++].label = "Free space";
        properties[count].label = "Opens at";
        snprintf(properties[count++].value, LISTING_PATH_CAPACITY, "%s", entry->path);
        return count;
    }
    properties[count].label = explorer->listing.kind == LOCATION_TRASH ? "Deleted from" : "Location";
    const char *path = explorer->listing.kind == LOCATION_TRASH ? entry->trash.original : entry->path, *slash = strrchr(path, '/');
    snprintf(properties[count++].value, LISTING_PATH_CAPACITY, "%.*s", slash && slash != path ? (int)(slash - path) : 1, path);
    properties[count].label = entry->is_directory ? "Contains" : "Size";
    if (entry->is_directory) snprintf(properties[count++].value, LISTING_PATH_CAPACITY, "%d items", listing_children((listing_entry_t *)entry));
    else size_text((uint64_t)entry->size, properties[count++].value, LISTING_PATH_CAPACITY);
    localtime_r(&entry->modified, &local);
    clock_format_date(&explorer->clock, &local, date, sizeof(date));
    clock_format_time(&explorer->clock, &local, clock, sizeof(clock));
    properties[count].label = explorer->listing.kind == LOCATION_TRASH ? "Deleted" : "Modified";
    snprintf(properties[count++].value, LISTING_PATH_CAPACITY, "%s %s", date, clock);
    if (entry->runs_as != RUNS_AS_NONE) {
        properties[count].label = "Runs as";
        snprintf(properties[count++].value, LISTING_PATH_CAPACITY, "%s", entry->runs_as == RUNS_AS_WINDOWS ? "Windows program" : "Linux program");
    }
    return count;
}

static void properties_draw(toolkit_canvas_t *canvas, explorer_t *explorer) {
    if (explorer->dialog_entry < 0 || explorer->dialog_entry >= explorer->listing.count) { explorer->dialog = DIALOG_NONE; return; }
    const listing_entry_t *entry = &explorer->listing.entries[explorer->dialog_entry];
    static property_t properties[PROPERTY_LIMIT];
    int count = properties_collect(explorer, entry, properties);
    float line = toolkit_text_line_height(canvas, BODY_SIZE) + LINE_GAP;
    toolkit_rectangle_t card = card_draw(canvas, line * (float)count);
    float y = card.y + DIALOG_PADDING + title_draw(canvas, &card, entry->name) + LINE_GAP * 2, value_x = card.x + DIALOG_PADDING + LABEL_WIDTH;
    for (int index = 0; index < count; index++, y += line) {
        toolkit_draw_text(canvas, &(toolkit_text_t){ properties[index].label, card.x + DIALOG_PADDING, y, BODY_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 });
        toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ properties[index].value, value_x, y, BODY_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY,
                                                             card.x + card.width - DIALOG_PADDING - value_x });
    }
    if (buttons_draw(canvas, &card, NULL, "Close")) explorer->dialog = DIALOG_NONE;
}

void dialogs_draw(toolkit_canvas_t *canvas, explorer_t *explorer) {
    char body[160];
    int selected = content_selected_count(explorer);
    dialog_opened = explorer->dialog != shown_dialog;
    shown_dialog = explorer->dialog;
    switch (explorer->dialog) {
    case DIALOG_DELETE_FOR_GOOD:
        snprintf(body, sizeof(body), "%d %s will be deleted for good. %s cannot be brought back from the Recycle Bin.", selected, selected == 1 ? "item" : "items",
                 selected == 1 ? "It" : "They");
        question_draw(canvas, explorer, "Delete for good?", body);
        break;
    case DIALOG_EMPTY_TRASH:
        snprintf(body, sizeof(body), "The %d items in the Recycle Bin will be deleted for good.", explorer->listing.count);
        question_draw(canvas, explorer, "Empty the Recycle Bin?", body);
        break;
    case DIALOG_PROPERTIES:
        properties_draw(canvas, explorer);
        break;
    case DIALOG_NONE:
        break;
    }
}

int dialogs_key(explorer_t *explorer, const toolkit_key_t *key) {
    if (explorer->dialog == DIALOG_NONE) return 0;
    if (key->keysym == XKB_KEY_Escape) explorer->dialog = DIALOG_NONE;
    return 1;   /* nothing behind an open dialog reacts to keys */
}
