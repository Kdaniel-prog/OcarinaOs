/* distribution/desktop/setup_wizard/account/page_account.c — page 9: name, user name, password, picture of the administrator (docs/design/setup-account-mockup.png). */
#include "setup_wizard.h"
#include "account.h"
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define PICTURE_WIDTH          360.0f
#define COLUMN_GAP             24.0f
#define FORM_GAP               16.0f
#define FIELD_LABEL_GAP        6.0f
#define FIELD_HEIGHT           40.0f
#define LABEL_SIZE             14.0f
#define HINT_SIZE              13.0f
#define HINT_ICON_SIZE         16.0f
#define HINT_GAP               8.0f
#define METER_TOP              8.0f
#define METER_HEIGHT           5.0f
#define METER_GAP              6.0f
#define METER_LABEL_WIDTH      90.0f
#define METER_BARS             4
#define METER_OFF              0x1FFFFFFFu
#define WEAK_COLOR             0xFFFF99A4u
#define FAIR_COLOR             0xFFFCE100u
#define STRONG_COLOR           0xFF6CCB5Fu
#define STRONG_TEXT            0xFF9BE28Fu
#define TOGGLE_WIDTH           78.0f
#define HINT_FIELD_WIDTH       260.0f
#define CHOOSER_PADDING        18.0f
#define CHOOSER_RADIUS         10.0f
#define CHOOSER_STROKE         0x0DFFFFFFu
#define CHOOSER_GAP            14.0f
#define CURRENT_SIZE           132.0f
#define CURRENT_RING           4.0f
#define CURRENT_RING_COLOR     0x1FFFFFFFu
#define CURRENT_TEXT_SIZE      48.0f
#define GRID_COLUMNS           4
#define GRID_GAP               10.0f
#define ICON_SHARE             0.52f    /* a 38 px icon in a 73 px circle of the grid */
#define GRID_TEXT_SIZE         20.0f
#define GRID_BORDER            2.0f
#define ACTION_HEIGHT          40.0f
#define ACTION_GAP             8.0f
#define GRADIENT_ANGLE         135.0f
#define INITIALS_START         0xFF4CC2FFu
#define INITIALS_END           0xFF8C52FFu
#define INITIALS_CAPACITY      12
#define PASSWORD_CAPACITY      128
#define TEXT_CAPACITY          192
#define DIALOG_WIDTH           640.0f
#define DIALOG_PADDING         24.0f
#define DIALOG_RADIUS          8.0f
#define DIALOG_FILL            0xFF2B2B2Bu
#define DIALOG_TITLE_SIZE      20.0f
#define DIALOG_ROW_HEIGHT      44.0f
#define DIALOG_LIST_ROWS       7
#define DIALOG_BUTTON_WIDTH    128.0f
#define DIALOG_BUTTON_HEIGHT   40.0f
#define PICTURE_FILE_LIMIT     128
#define PICTURE_SEARCH_DEPTH   4
#define PICTURE_ROOT           "/mnt"

typedef struct {
    const char     *icon;              /* NULL: the initials */
    toolkit_color_t start, end;        /* the circle's gradient (.picture-grid span.tint-a...) */
} picture_style_t;

static const picture_style_t picture_styles[SETUP_PICTURE_FILE] = {
    [SETUP_PICTURE_INITIALS]    = { NULL, INITIALS_START, INITIALS_END },
    [SETUP_PICTURE_PLANET]      = { "ic_fluent_planet_24_color", 0xFF1F3B5Cu, 0xFF2B5876u },
    [SETUP_PICTURE_STAR]        = { "ic_fluent_star_24_color", 0xFF3C2A5Eu, 0xFF5B3F8Cu },
    [SETUP_PICTURE_PAW_PRINT]   = { "ic_fluent_animal_paw_print_24_color", 0xFF1E4D44u, 0xFF2F7A63u },
    [SETUP_PICTURE_FOOD]        = { "ic_fluent_food_24_color", 0xFF5C3A1Fu, 0xFF8C5A2Bu },
    [SETUP_PICTURE_PAINT_BRUSH] = { "ic_fluent_paint_brush_24_color", 0xFF1F3B5Cu, 0xFF2B5876u },
    [SETUP_PICTURE_BOOK]        = { "ic_fluent_book_open_24_color", 0xFF3C2A5Eu, 0xFF5B3F8Cu },
    [SETUP_PICTURE_VIDEO]       = { "ic_fluent_video_24_color", 0xFF1E4D44u, 0xFF2F7A63u },
};

static const char *const picture_names[SETUP_PICTURE_FILE] = {
    "Initials", "Planet", "Star", "Paw print", "Food", "Paint brush", "Book", "Video camera",
};

typedef struct {
    char             password[PASSWORD_CAPACITY], repeat[PASSWORD_CAPACITY];
    int              password_hidden, repeat_hidden;
    int              user_name_edited;   /* the user typed a user name: the full name no longer suggests one */
    setup_scroll_t   scroll;
    toolkit_image_t *picture;            /* the chosen file, loaded for the circles */
    char             picture_loaded[SETUP_PICTURE_PATH_CAPACITY];
    int              chooser_open, chooser_count, chooser_selected;
    float            chooser_scroll;
    char             chooser_files[PICTURE_FILE_LIMIT][SETUP_PICTURE_PATH_CAPACITY];
} account_page_t;

static account_page_t page_state = { .password_hidden = 1, .repeat_hidden = 1 };

typedef struct {
    toolkit_canvas_t *canvas;
    setup_wizard_t   *wizard;
} page_t;

static int family_name_first(const setup_answers_t *answers) {
    return !strncmp(setup_languages[answers->language].locale, "hu", 2);
}

/* "KA" for "Kovács Anna": the first character of the first two words, ASCII letters in upper case. */
static void initials_make(const char *full_name, char initials[INITIALS_CAPACITY]) {
    size_t length = 0;
    int words = 0;
    for (const char *word = full_name; *word && words < 2; words++) {
        while (*word == ' ') word++;
        if (!*word) break;
        size_t character = 1;
        while (((unsigned char)word[character] & 0xC0) == 0x80) character++;   /* UTF-8 continuation bytes */
        if (length + character >= INITIALS_CAPACITY) break;
        memcpy(initials + length, word, character);
        if (character == 1 && word[0] >= 'a' && word[0] <= 'z') initials[length] = (char)(word[0] - 'a' + 'A');
        length += character;
        word += strcspn(word, " ");
    }
    initials[length] = 0;
}

/* Hashes the password once both fields agree, so the plain text never leaves the page. */
static void password_update(setup_account_t *account) {
    account->password_hash[0] = 0;
    if (page_state.password[0] && !strcmp(page_state.password, page_state.repeat))
        setup_password_hash(page_state.password, account->password_hash, sizeof(account->password_hash));
}

static void account_leave(setup_wizard_t *wizard) {
    (void)wizard;
    page_state.chooser_open = 0;
}

static float field_label(toolkit_canvas_t *canvas, const char *label, float x, float y) {
    toolkit_draw_text(canvas, &(toolkit_text_t){ label, x, y, LABEL_SIZE, TOOLKIT_WEIGHT_MEDIUM, TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
    return toolkit_text_line_height(canvas, LABEL_SIZE) + FIELD_LABEL_GAP;
}

static float hint_line(toolkit_canvas_t *canvas, const char *icon, toolkit_color_t color, const char *text, const toolkit_rectangle_t *area) {
    float line = toolkit_text_line_height(canvas, HINT_SIZE), x = area->x;
    if (icon) {
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ icon, { x, area->y + (line - HINT_ICON_SIZE) / 2, HINT_ICON_SIZE, HINT_ICON_SIZE }, color });
        x += HINT_ICON_SIZE + HINT_GAP;
    }
    return toolkit_draw_text(canvas, &(toolkit_text_t){ text, x, area->y, HINT_SIZE, TOOLKIT_WEIGHT_REGULAR, color, area->x + area->width - x });
}

/* "Your name" and "User name" with the home folder or what is wrong with the name; returns the height. */
static float names_draw(const page_t *page, const toolkit_rectangle_t *area) {
    toolkit_canvas_t *canvas = page->canvas;
    setup_account_t *account = &page->wizard->answers.account;
    float width = (area->width - FORM_GAP) / 2, label = field_label(canvas, "Your name", area->x, area->y);
    field_label(canvas, "User name", area->x + width + FORM_GAP, area->y);
    float y = area->y + label;
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Your name", .first_focus = 1 });
    if (toolkit_text_field(canvas, &(toolkit_text_field_t){ { area->x, y, width, FIELD_HEIGHT }, account->full_name, SETUP_FULL_NAME_CAPACITY, "First and last name",
                                                           NULL, 0 }) && !page_state.user_name_edited)
        setup_user_name_suggest(account->full_name, family_name_first(&page->wizard->answers), account->user_name, sizeof(account->user_name));
    toolkit_next(canvas, &(toolkit_next_t){ .name = "User name" });
    if (toolkit_text_field(canvas, &(toolkit_text_field_t){ { area->x + width + FORM_GAP, y, width, FIELD_HEIGHT }, account->user_name, SETUP_USER_NAME_CAPACITY,
                                                           "Lower-case letters", NULL, 0 }))
        page_state.user_name_edited = account->user_name[0] != 0;
    y += FIELD_HEIGHT + FIELD_LABEL_GAP;
    char hint[TEXT_CAPACITY];
    setup_user_name_check_t check = setup_user_name_check(account->user_name);
    const char *problem = check == SETUP_USER_NAME_INVALID ? "Start with a lower-case letter; then letters, digits, - and _."
                        : check == SETUP_USER_NAME_RESERVED ? "The system uses this name. Choose another one." : NULL;
    snprintf(hint, sizeof(hint), "Your home folder: /home/%s", account->user_name);
    float hint_height = check == SETUP_USER_NAME_EMPTY ? 0
                      : hint_line(canvas, problem ? "ic_fluent_warning_20_regular" : NULL, problem ? WEAK_COLOR : TOOLKIT_COLOR_TEXT_SECONDARY, problem ? problem : hint,
                                  &(toolkit_rectangle_t){ area->x + width + FORM_GAP, y, width, 0 });
    return y + hint_height - area->y;
}

static void strength_meter_draw(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area) {
    static const char *const names[] = { "", "Weak", "Fair", "Strong", "Very strong" };
    static const toolkit_color_t bars[] = { METER_OFF, WEAK_COLOR, FAIR_COLOR, STRONG_COLOR, STRONG_COLOR };
    static const toolkit_color_t texts[] = { TOOLKIT_COLOR_TEXT_SECONDARY, WEAK_COLOR, FAIR_COLOR, STRONG_TEXT, STRONG_TEXT };
    setup_strength_t strength = setup_password_strength(page_state.password);
    float line = toolkit_text_line_height(canvas, HINT_SIZE), bar_width = (area->width - METER_LABEL_WIDTH - (METER_BARS - 1) * METER_GAP) / METER_BARS;
    for (int bar = 0; bar < METER_BARS; bar++)
        toolkit_draw_box(canvas, &(toolkit_box_t){ { area->x + bar * (bar_width + METER_GAP), area->y + (line - METER_HEIGHT) / 2, bar_width, METER_HEIGHT },
                                                   METER_HEIGHT / 2, bar < (int)strength ? bars[strength] : METER_OFF, NULL, 0, 0 });
    toolkit_draw_text(canvas, &(toolkit_text_t){ names[strength], area->x + area->width - METER_LABEL_WIDTH + 2 * METER_GAP, area->y, HINT_SIZE,
                                                 TOOLKIT_WEIGHT_SEMIBOLD, texts[strength], 0 });
}

/* The two password fields, the strength meter and whether they match; returns the height. */
static float passwords_draw(const page_t *page, const toolkit_rectangle_t *area) {
    toolkit_canvas_t *canvas = page->canvas;
    setup_account_t *account = &page->wizard->answers.account;
    float width = (area->width - FORM_GAP) / 2, label = field_label(canvas, "Password", area->x, area->y);
    field_label(canvas, "Repeat password", area->x + width + FORM_GAP, area->y);
    float y = area->y + label;
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Password" });
    int changed = toolkit_password_field(canvas, &(toolkit_password_field_t){ { { area->x, y, width, FIELD_HEIGHT }, page_state.password, PASSWORD_CAPACITY, NULL,
                                                                                NULL, 0 }, &page_state.password_hidden });
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Repeat password" });
    changed |= toolkit_password_field(canvas, &(toolkit_password_field_t){ { { area->x + width + FORM_GAP, y, width, FIELD_HEIGHT }, page_state.repeat,
                                                                             PASSWORD_CAPACITY, NULL, NULL, 0 }, &page_state.repeat_hidden });
    if (changed) password_update(account);
    y += FIELD_HEIGHT + METER_TOP;
    float height = toolkit_text_line_height(canvas, HINT_SIZE);
    if (page_state.password[0]) strength_meter_draw(canvas, &(toolkit_rectangle_t){ area->x, y, width, 0 });
    if (page_state.repeat[0]) {
        int match = !strcmp(page_state.password, page_state.repeat);
        float hint = hint_line(canvas, match ? "ic_fluent_checkmark_20_regular" : "ic_fluent_warning_20_regular", match ? STRONG_TEXT : WEAK_COLOR,
                               match ? "Passwords match" : "The passwords are not the same yet", &(toolkit_rectangle_t){ area->x + width + FORM_GAP, y, width, 0 });
        if (hint > height) height = hint;
    }
    return y + height - area->y;
}

static float account_cards_draw(const page_t *page, const toolkit_rectangle_t *area) {
    toolkit_canvas_t *canvas = page->canvas;
    setup_account_t *account = &page->wizard->answers.account;
    setup_card_t sign_in = { "ic_fluent_person_circle_24_regular", "Sign in automatically",
                             "Skip the password when this computer starts. Only for a computer nobody else uses.", SETUP_CARD_SETTING, TOGGLE_WIDTH, 0 };
    setup_card_t hint = { "ic_fluent_key_24_regular", "Password hint", "Shown after a wrong password", SETUP_CARD_SETTING, HINT_FIELD_WIDTH, 0 };
    float first = setup_card_height(canvas, &sign_in, area->width), second = setup_card_height(canvas, &hint, area->width);
    toolkit_rectangle_t control = setup_card_draw(canvas, &sign_in, &(toolkit_rectangle_t){ area->x, area->y, area->width, first }, SETUP_CARD_FIRST);
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Sign in automatically" });
    toolkit_toggle(canvas, &(toolkit_toggle_t){ control, &account->automatic_sign_in, 0 });
    float y = area->y + first + SETUP_CARD_GROUP_GAP;
    control = setup_card_draw(canvas, &hint, &(toolkit_rectangle_t){ area->x, y, area->width, second }, SETUP_CARD_LAST);
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Password hint" });
    toolkit_text_field(canvas, &(toolkit_text_field_t){ { control.x, control.y + (control.height - FIELD_HEIGHT) / 2, control.width, FIELD_HEIGHT },
                                                        account->password_hint, SETUP_PASSWORD_HINT_CAPACITY, "Optional", NULL, 0 });
    return y + second - area->y;
}

/* Returns the bottom of the form. */
static float form_draw(const page_t *page, const toolkit_rectangle_t *column) {
    float y = column->y;
    y += names_draw(page, column) + FORM_GAP;
    y += passwords_draw(page, &(toolkit_rectangle_t){ column->x, y, column->width, 0 }) + FORM_GAP;
    const char *example = family_name_first(&page->wizard->answers) ? "“Kedden mindig süt a nap”" : "“Tuesdays are always sunny”";
    char tip[TEXT_CAPACITY];
    snprintf(tip, sizeof(tip), "A short sentence you can remember, like %s, makes a strong password.", example);
    float line = toolkit_text_line_height(page->canvas, HINT_SIZE);
    toolkit_draw_icon(page->canvas, &(toolkit_icon_t){ "ic_fluent_lightbulb_24_color", { column->x, y + (line - HINT_ICON_SIZE) / 2, HINT_ICON_SIZE, HINT_ICON_SIZE }, 0 });
    y += hint_line(page->canvas, NULL, TOOLKIT_COLOR_TEXT_SECONDARY, tip, &(toolkit_rectangle_t){ column->x + HINT_ICON_SIZE + HINT_GAP, y,
                                                                                                  column->width - HINT_ICON_SIZE - HINT_GAP, 0 }) + FORM_GAP;
    return y + account_cards_draw(page, &(toolkit_rectangle_t){ column->x, y, column->width, 0 });
}

static void picture_file_ensure(const setup_account_t *account) {
    if (account->picture != SETUP_PICTURE_FILE || !strcmp(page_state.picture_loaded, account->picture_file)) return;
    if (page_state.picture) toolkit_image_close(page_state.picture);
    page_state.picture = toolkit_image_load(account->picture_file, SETUP_ACCOUNT_PICTURE_SIZE);
    snprintf(page_state.picture_loaded, sizeof(page_state.picture_loaded), "%s", account->picture_file);
}

/* One round picture: the initials, an icon on its tint, or the chosen photo. */
static void picture_draw(const page_t *page, setup_picture_t picture, const toolkit_rectangle_t *circle, float text_size) {
    toolkit_canvas_t *canvas = page->canvas;
    const setup_account_t *account = &page->wizard->answers.account;
    if (picture == SETUP_PICTURE_FILE && page_state.picture) { toolkit_draw_image_round(canvas, page_state.picture, circle); return; }
    const picture_style_t *style = &picture_styles[picture == SETUP_PICTURE_FILE ? SETUP_PICTURE_INITIALS : picture];
    const toolkit_gradient_stop_t stops[] = { { 0, style->start }, { 1, style->end } };
    toolkit_gradient_t gradient = { *circle, 0, 0, 0, 0, 0, 0, 0, stops, 2 };
    toolkit_gradient_set_angle(&gradient, GRADIENT_ANGLE);
    toolkit_draw_box(canvas, &(toolkit_box_t){ *circle, circle->width / 2, 0, &gradient, 0, 0 });
    if (style->icon) {
        float icon = circle->width * ICON_SHARE;
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ style->icon, { circle->x + (circle->width - icon) / 2, circle->y + (circle->height - icon) / 2, icon, icon }, 0 });
        return;
    }
    char initials[INITIALS_CAPACITY];
    initials_make(account->full_name, initials);
    toolkit_text_t text = { initials[0] ? initials : "?", 0, circle->y + (circle->height - toolkit_text_line_height(canvas, text_size)) / 2, text_size,
                            TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    text.x = circle->x + (circle->width - toolkit_text_width(canvas, &text)) / 2;
    toolkit_draw_text(canvas, &text);
}

static void grid_draw(const page_t *page, const toolkit_rectangle_t *area) {
    toolkit_canvas_t *canvas = page->canvas;
    setup_account_t *account = &page->wizard->answers.account;
    float size = (area->width - (GRID_COLUMNS - 1) * GRID_GAP) / GRID_COLUMNS;
    for (int picture = 0; picture < SETUP_PICTURE_FILE; picture++) {
        toolkit_rectangle_t circle = { area->x + (picture % GRID_COLUMNS) * (size + GRID_GAP), area->y + (picture / GRID_COLUMNS) * (size + GRID_GAP), size, size };
        int chosen = (int)account->picture == picture;
        toolkit_next(canvas, &(toolkit_next_t){ .name = picture_names[picture] });
        uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ circle, TOOLKIT_REGION_FOCUSABLE | (chosen ? TOOLKIT_REGION_CHECKED : 0), NULL, 1 });
        if (state & TOOLKIT_ACTIVATED) account->picture = (setup_picture_t)picture;
        picture_draw(page, (setup_picture_t)picture, &circle, GRID_TEXT_SIZE);
        if (chosen || (state & TOOLKIT_HOVERED))
            toolkit_draw_box(canvas, &(toolkit_box_t){ circle, size / 2, 0, NULL, chosen ? TOOLKIT_COLOR_TEXT_PRIMARY : TOOLKIT_COLOR_STROKE_CONTROL, GRID_BORDER });
        if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, &circle, size / 2);
    }
}

/* Image files on the drives under /mnt (USB sticks, other disks), a few folders deep. */
static void picture_files_find(const char *directory, int depth) {
    DIR *folder = opendir(directory);
    if (!folder) return;
    for (struct dirent *entry; page_state.chooser_count < PICTURE_FILE_LIMIT && (entry = readdir(folder));) {
        if (entry->d_name[0] == '.') continue;
        char path[SETUP_PICTURE_PATH_CAPACITY];
        if (snprintf(path, sizeof(path), "%s/%s", directory, entry->d_name) >= (int)sizeof(path)) continue;
        struct stat status;
        if (stat(path, &status) < 0) continue;
        if (S_ISDIR(status.st_mode) && depth > 0) { picture_files_find(path, depth - 1); continue; }
        const char *extension = strrchr(entry->d_name, '.');
        if (S_ISREG(status.st_mode) && extension && (!strcasecmp(extension, ".png") || !strcasecmp(extension, ".jpg") || !strcasecmp(extension, ".jpeg")))
            snprintf(page_state.chooser_files[page_state.chooser_count++], SETUP_PICTURE_PATH_CAPACITY, "%s", path);
    }
    closedir(folder);
}

static void chooser_open(void) {
    page_state.chooser_count = 0;
    page_state.chooser_selected = -1;
    page_state.chooser_scroll = 0;
    picture_files_find(PICTURE_ROOT, PICTURE_SEARCH_DEPTH);
    page_state.chooser_open = 1;
}

static void chooser_finish(setup_account_t *account, int accept) {
    if (accept && page_state.chooser_selected >= 0) {
        snprintf(account->picture_file, sizeof(account->picture_file), "%s", page_state.chooser_files[page_state.chooser_selected]);
        account->picture = SETUP_PICTURE_FILE;
    }
    page_state.chooser_open = 0;
}

/* The "Choose a picture" dialog: the image files found, Cancel and Use picture. */
static void chooser_draw(const page_t *page) {
    toolkit_canvas_t *canvas = page->canvas;
    toolkit_modal_begin(canvas);
    float list_height = DIALOG_LIST_ROWS * DIALOG_ROW_HEIGHT, title_line = toolkit_text_line_height(canvas, DIALOG_TITLE_SIZE);
    float height = 2 * DIALOG_PADDING + title_line + DIALOG_PADDING + list_height + DIALOG_PADDING + DIALOG_BUTTON_HEIGHT;
    toolkit_rectangle_t dialog = { (toolkit_canvas_width(canvas) - DIALOG_WIDTH) / 2, (toolkit_canvas_height(canvas) - height) / 2, DIALOG_WIDTH, height };
    toolkit_draw_box(canvas, &(toolkit_box_t){ dialog, DIALOG_RADIUS, DIALOG_FILL, NULL, TOOLKIT_COLOR_STROKE_CONTROL, 1 });
    float x = dialog.x + DIALOG_PADDING, width = dialog.width - 2 * DIALOG_PADDING, y = dialog.y + DIALOG_PADDING;
    toolkit_draw_text(canvas, &(toolkit_text_t){ "Choose a picture", x, y, DIALOG_TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
    y += title_line + DIALOG_PADDING;
    toolkit_rectangle_t list = { x, y, width, list_height };
    if (!page_state.chooser_count)
        toolkit_draw_text(canvas, &(toolkit_text_t){ "No PNG or JPEG pictures were found. Plug in a USB stick with your photo and press Choose a file again.",
                                                     x, y, LABEL_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, width });
    toolkit_region(canvas, &(toolkit_region_t){ list, 0, &page_state.chooser_scroll, 0 });
    float maximum = page_state.chooser_count * DIALOG_ROW_HEIGHT - list_height;
    if (page_state.chooser_scroll > maximum) page_state.chooser_scroll = maximum;
    if (page_state.chooser_scroll < 0) page_state.chooser_scroll = 0;
    toolkit_clip_t saved = toolkit_clip_narrow(canvas, &list);
    for (int index = 0; index < page_state.chooser_count; index++) {
        toolkit_rectangle_t row = { x, y + index * DIALOG_ROW_HEIGHT - page_state.chooser_scroll, width, DIALOG_ROW_HEIGHT };
        if (row.y + row.height < list.y || row.y > list.y + list.height) continue;
        const char *name = page_state.chooser_files[index] + strlen(PICTURE_ROOT) + 1;
        toolkit_next(canvas, &(toolkit_next_t){ .name = name, .first_focus = index == 0 });
        if (toolkit_card(canvas, &(toolkit_card_t){ row, TOOLKIT_CARD_ROW, index == page_state.chooser_selected, 2, DIALOG_RADIUS * 3 / 4, 0 }) & TOOLKIT_ACTIVATED)
            page_state.chooser_selected = index;
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_image_20_regular", { row.x + HINT_GAP * 2, row.y + (row.height - HINT_ICON_SIZE) / 2, HINT_ICON_SIZE,
                                                     HINT_ICON_SIZE }, TOOLKIT_COLOR_TEXT_SECONDARY });
        toolkit_draw_text(canvas, &(toolkit_text_t){ name, row.x + HINT_GAP * 3 + HINT_ICON_SIZE, row.y + (row.height - toolkit_text_line_height(canvas, LABEL_SIZE)) / 2,
                                                     LABEL_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, row.width - HINT_GAP * 4 - HINT_ICON_SIZE });
    }
    toolkit_clip_restore(canvas, &saved);
    y += list_height + DIALOG_PADDING;
    setup_account_t *account = &page->wizard->answers.account;
    float right = dialog.x + dialog.width - DIALOG_PADDING;
    if (toolkit_button(canvas, &(toolkit_button_t){ { right - DIALOG_BUTTON_WIDTH, y, DIALOG_BUTTON_WIDTH, DIALOG_BUTTON_HEIGHT }, "Use picture", NULL,
                                                    TOOLKIT_BUTTON_ACCENT, 0, 0, page_state.chooser_selected < 0, 0 }))
        chooser_finish(account, 1);
    if (toolkit_button(canvas, &(toolkit_button_t){ { right - 2 * DIALOG_BUTTON_WIDTH - ACTION_GAP, y, DIALOG_BUTTON_WIDTH, DIALOG_BUTTON_HEIGHT }, "Cancel", NULL,
                                                    TOOLKIT_BUTTON_STANDARD, 0, 0, 0, 0 }))
        chooser_finish(account, 0);
}

/* The .picture-chooser card; returns its bottom. */
static float picture_column_draw(const page_t *page, const toolkit_rectangle_t *column) {
    static float card_height;   /* from the last frame: the card is drawn before its content */
    toolkit_canvas_t *canvas = page->canvas;
    const setup_account_t *account = &page->wizard->answers.account;
    picture_file_ensure(account);
    toolkit_draw_box(canvas, &(toolkit_box_t){ { column->x, column->y, column->width, card_height }, CHOOSER_RADIUS, TOOLKIT_COLOR_CARD, NULL, CHOOSER_STROKE, 1 });
    float x = column->x + CHOOSER_PADDING, width = column->width - 2 * CHOOSER_PADDING, y = column->y + CHOOSER_PADDING;
    y += toolkit_draw_text(canvas, &(toolkit_text_t){ "Account picture", x, y, LABEL_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 }) + CHOOSER_GAP;
    toolkit_rectangle_t current = { x + (width - CURRENT_SIZE) / 2, y, CURRENT_SIZE, CURRENT_SIZE };
    toolkit_draw_box(canvas, &(toolkit_box_t){ { current.x - CURRENT_RING, current.y - CURRENT_RING, CURRENT_SIZE + 2 * CURRENT_RING, CURRENT_SIZE + 2 * CURRENT_RING },
                                               CURRENT_SIZE / 2 + CURRENT_RING, CURRENT_RING_COLOR, NULL, 0, 0 });
    picture_draw(page, account->picture, &current, CURRENT_TEXT_SIZE);
    y += CURRENT_SIZE + CHOOSER_GAP;
    float size = (width - (GRID_COLUMNS - 1) * GRID_GAP) / GRID_COLUMNS;
    grid_draw(page, &(toolkit_rectangle_t){ x, y, width, 0 });
    y += 2 * size + GRID_GAP + CHOOSER_GAP;
    float button_width = (width - ACTION_GAP) / 2;
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Take a photo: no camera found" });
    toolkit_button(canvas, &(toolkit_button_t){ { x, y, button_width, ACTION_HEIGHT }, "Take a photo", "ic_fluent_camera_24_regular", TOOLKIT_BUTTON_STANDARD, 0, 0, 1, 1 });
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Choose a file" });
    if (toolkit_button(canvas, &(toolkit_button_t){ { x + button_width + ACTION_GAP, y, button_width, ACTION_HEIGHT }, "Choose a file", "ic_fluent_image_20_regular",
                                                    TOOLKIT_BUTTON_STANDARD, 0, 0, 0, 1 }))
        chooser_open();
    float bottom = y + ACTION_HEIGHT + CHOOSER_PADDING;
    if (bottom - column->y != card_height) toolkit_redraw_after(canvas, 0);
    card_height = bottom - column->y;
    return bottom;
}

static void account_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout) {
    const toolkit_rectangle_t *body = &layout->body;
    page_t page = { canvas, wizard };
    float top = setup_scroll_begin(canvas, &page_state.scroll, body);
    float left = form_draw(&page, &(toolkit_rectangle_t){ body->x, top, body->width - PICTURE_WIDTH - COLUMN_GAP, 0 });
    float right = picture_column_draw(&page, &(toolkit_rectangle_t){ body->x + body->width - PICTURE_WIDTH, top, PICTURE_WIDTH, 0 });
    setup_scroll_end(canvas, &page_state.scroll, body, left > right ? left : right);
    if (page_state.chooser_open) chooser_draw(&page);
}

static int account_key(setup_wizard_t *wizard, const toolkit_key_t *key) {
    if (!page_state.chooser_open) return 0;
    if (key->keysym == XKB_KEY_Escape) chooser_finish(&wizard->answers.account, 0);
    else if (key->keysym == XKB_KEY_Return || key->keysym == XKB_KEY_KP_Enter) chooser_finish(&wizard->answers.account, 1);
    return 1;
}

static int account_can_continue(const setup_wizard_t *wizard) {
    const setup_account_t *account = &wizard->answers.account;
    return account->full_name[0] && setup_user_name_check(account->user_name) == SETUP_USER_NAME_VALID && account->password_hash[0];
}

const setup_page_t setup_page_account = {
    .title = "Create your account",
    .lead = "You sign in with this account. It is also the administrator of this computer.",
    .draw = account_draw,
    .key = account_key,
    .can_continue = account_can_continue,
    .leave = account_leave,
};
