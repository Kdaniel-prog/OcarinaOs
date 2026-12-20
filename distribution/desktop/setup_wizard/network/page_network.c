/* distribution/desktop/setup_wizard/network/page_network.c — page 6: the wired connection, the Wi-Fi adapters and "Skip for now" (docs/design/setup-network-mockup.png). */
#include "setup_wizard.h"
#include "clock/clock_settings.h"
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>

#define SIDE_WIDTH             380.0f
#define COLUMN_GAP             24.0f
#define CARD_PADDING_X         18.0f
#define CARD_PADDING_Y         16.0f
#define CARD_RADIUS            8.0f
#define CARD_GAP               16.0f
#define CARD_BOTTOM            18.0f
#define CARD_ICON_SIZE         30.0f
#define CARD_TITLE_SIZE        16.0f
#define TEXT_SIZE              14.0f
#define SMALL_SIZE             12.8f
#define ONLINE_FILL            0x1A6CCB5Fu   /* rgba(108, 203, 95, 0.1) */
#define ONLINE_STROKE          0x666CCB5Fu
#define ONLINE_TEXT            0xFF9BE28Fu
#define ONLINE_DOT             0xFF6CCB5Fu
#define ONLINE_DOT_RING        0x336CCB5Fu
#define WAITING_DOT            0xFFFCE100u
#define OFFLINE_DOT            0xFF8F8F8Fu
#define DOT_SIZE               10.0f
#define DOT_RING               4.0f
#define DOT_GAP                8.0f
#define LABEL_BOTTOM           8.0f
#define LABEL_GAP              8.0f
#define LIST_RADIUS            8.0f
#define LIST_STROKE            0x0DFFFFFFu
#define LIST_PADDING           6.0f
#define ROW_HEIGHT             46.0f
#define ROW_GAP                2.0f
#define ROW_PADDING_X          14.0f
#define ROW_ICON_SIZE          22.0f
#define ROW_GAP_X              14.0f
#define INFO_PADDING_X         18.0f
#define INFO_PADDING_Y         16.0f
#define INFO_ICON_SIZE         26.0f
#define INFO_GAP               14.0f
#define INFO_TITLE_BOTTOM      4.0f
#define SIDE_GAP               12.0f
#define SKIP_WIDTH             128.0f   /* the footer's Back and Next size (frame.c) */
#define SKIP_HEIGHT            44.0f
#define FOOTER_PADDING_X       48.0f
#define INTERFACE_LIMIT        8
#define TEXT_CAPACITY          160
#define REFRESH_INTERVAL       2000

typedef struct {
    char name[IF_NAMESIZE];
    int  wireless, running;
    char address[INET_ADDRSTRLEN];     /* "" until DHCP gave one */
} interface_t;

typedef struct {
    interface_t interfaces[INTERFACE_LIMIT];
    int         count;
    int         internet;              /* a time server answered: the internet is reachable */
} network_state_t;

typedef struct {
    const char *icon, *title, *text;
} info_t;

static setup_scroll_t page_scroll;

static interface_t *interface_slot(network_state_t *state, const char *name) {
    for (int index = 0; index < state->count; index++)
        if (!strcmp(state->interfaces[index].name, name)) return &state->interfaces[index];
    if (state->count == INTERFACE_LIMIT) return NULL;
    interface_t *slot = &state->interfaces[state->count++];
    *slot = (interface_t){ .wireless = !strncmp(name, "wl", 2) };   /* wlan0, wlp2s0: the kernel's and udev's Wi-Fi names */
    snprintf(slot->name, sizeof(slot->name), "%s", name);
    return slot;
}

/* The interfaces from getifaddrs (netlink RTM_GETLINK and RTM_GETADDR), the loopback left out. */
static void network_read(network_state_t *state) {
    *state = (network_state_t){ 0 };
    struct ifaddrs *list;
    if (getifaddrs(&list) == 0) {
        for (struct ifaddrs *entry = list; entry; entry = entry->ifa_next) {
            if (entry->ifa_flags & IFF_LOOPBACK) continue;
            interface_t *slot = interface_slot(state, entry->ifa_name);
            if (!slot) continue;
            slot->running |= (entry->ifa_flags & IFF_RUNNING) != 0;
            if (entry->ifa_addr && entry->ifa_addr->sa_family == AF_INET)
                inet_ntop(AF_INET, &((struct sockaddr_in *)entry->ifa_addr)->sin_addr, slot->address, sizeof(slot->address));
        }
        freeifaddrs(list);
    }
    setup_time_sync_status_t status;
    setup_time_sync_status_read(&status);
    state->internet = status.state == SETUP_TIME_SYNC_SYNCHRONIZED;
}

static void status_dot_draw(toolkit_canvas_t *canvas, toolkit_color_t color, float x, float middle) {
    if (color == ONLINE_DOT)
        toolkit_draw_box(canvas, &(toolkit_box_t){ { x - DOT_RING, middle - DOT_SIZE / 2 - DOT_RING, DOT_SIZE + 2 * DOT_RING, DOT_SIZE + 2 * DOT_RING },
                                                   DOT_SIZE / 2 + DOT_RING, ONLINE_DOT_RING, NULL, 0, 0 });
    toolkit_draw_box(canvas, &(toolkit_box_t){ { x, middle - DOT_SIZE / 2, DOT_SIZE, DOT_SIZE }, DOT_SIZE / 2, color, NULL, 0, 0 });
}

/* The .connection-card of a wired interface: green while it reaches the internet; returns its height. */
static float wired_card_draw(toolkit_canvas_t *canvas, const network_state_t *state, const interface_t *interface, const toolkit_rectangle_t *area) {
    int online = interface && interface->running && interface->address[0] && state->internet;
    const char *status = !interface ? "No network cable found" : !interface->running ? "Cable unplugged" : !interface->address[0] ? "Getting an address…"
                       : state->internet ? "Connected, internet" : "Connected, no internet yet";
    toolkit_color_t dot = online ? ONLINE_DOT : interface && interface->running ? WAITING_DOT : OFFLINE_DOT;
    char detail[TEXT_CAPACITY];
    if (interface && interface->address[0]) snprintf(detail, sizeof(detail), "Wired network %s · %s", interface->name, interface->address);
    else snprintf(detail, sizeof(detail), interface ? "Wired network %s" : "Plug in a cable, or use Wi-Fi", interface ? interface->name : "");
    toolkit_text_t status_text = { status, 0, 0, TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, online ? ONLINE_TEXT : TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
    float status_width = toolkit_text_width(canvas, &status_text);
    float text_x = area->x + CARD_PADDING_X + CARD_ICON_SIZE + CARD_GAP;
    float text_width = area->x + area->width - CARD_PADDING_X - status_width - DOT_SIZE - DOT_GAP - CARD_GAP - text_x;
    toolkit_text_t title = { "Ethernet", text_x, 0, CARD_TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, text_width };
    toolkit_text_t text = { detail, text_x, 0, SMALL_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, text_width };
    float title_height = toolkit_text_height(canvas, &title), height = 2 * CARD_PADDING_Y + title_height + toolkit_text_height(canvas, &text);
    toolkit_draw_box(canvas, &(toolkit_box_t){ { area->x, area->y, area->width, height }, CARD_RADIUS, online ? ONLINE_FILL : TOOLKIT_COLOR_CARD, NULL,
                                               online ? ONLINE_STROKE : LIST_STROKE, 1 });
    float middle = area->y + height / 2;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ interface && interface->running ? "ic_fluent_plug_connected_24_regular" : "ic_fluent_plug_disconnected_24_regular",
                                                 { area->x + CARD_PADDING_X, middle - CARD_ICON_SIZE / 2, CARD_ICON_SIZE, CARD_ICON_SIZE }, TOOLKIT_COLOR_TEXT_PRIMARY });
    title.y = area->y + CARD_PADDING_Y;
    text.y = title.y + title_height;
    toolkit_draw_text(canvas, &title);
    toolkit_draw_text(canvas, &text);
    status_text.x = area->x + area->width - CARD_PADDING_X - status_width;
    status_text.y = middle - toolkit_text_line_height(canvas, TEXT_SIZE) / 2;
    status_dot_draw(canvas, dot, status_text.x - DOT_GAP - DOT_SIZE, middle);
    toolkit_draw_text(canvas, &status_text);
    return height;
}

static float row_draw(toolkit_canvas_t *canvas, const char *icon, const char *text, const toolkit_rectangle_t *area) {
    float middle = area->y + ROW_HEIGHT / 2, x = area->x + ROW_PADDING_X;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ icon, { x, middle - ROW_ICON_SIZE / 2, ROW_ICON_SIZE, ROW_ICON_SIZE }, TOOLKIT_COLOR_TEXT_SECONDARY });
    x += ROW_ICON_SIZE + ROW_GAP_X;
    toolkit_text_t label = { text, x, 0, TEXT_SIZE, TOOLKIT_WEIGHT_MEDIUM, TOOLKIT_COLOR_TEXT_PRIMARY, area->x + area->width - ROW_PADDING_X - x };
    float height = toolkit_text_height(canvas, &label);
    label.y = height < ROW_HEIGHT ? middle - height / 2 : area->y;
    toolkit_draw_text(canvas, &label);
    return height > ROW_HEIGHT ? height : ROW_HEIGHT;
}

/* "Wi-Fi networks": the adapters found; returns the bottom. */
static float wireless_draw(toolkit_canvas_t *canvas, const network_state_t *state, const toolkit_rectangle_t *area) {
    int adapters = 0;
    for (int index = 0; index < state->count; index++) adapters += state->interfaces[index].wireless;
    char count[TEXT_CAPACITY];
    snprintf(count, sizeof(count), adapters == 0 ? "no adapter" : adapters == 1 ? "1 adapter" : "%d adapters", adapters);
    toolkit_text_t label = { "Wi-Fi networks", area->x, area->y, TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    toolkit_draw_text(canvas, &label);
    float line = toolkit_text_line_height(canvas, TEXT_SIZE);
    toolkit_draw_text(canvas, &(toolkit_text_t){ count, area->x + toolkit_text_width(canvas, &label) + LABEL_GAP, area->y + (line - toolkit_text_line_height(canvas, SMALL_SIZE)),
                                                 SMALL_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 });
    float top = area->y + line + LABEL_BOTTOM, y = top + LIST_PADDING;
    toolkit_rectangle_t row = { area->x + LIST_PADDING, y, area->width - 2 * LIST_PADDING, 0 };
    static float list_height;   /* from the last frame: the box is drawn before its rows */
    toolkit_draw_box(canvas, &(toolkit_box_t){ { area->x, top, area->width, list_height }, LIST_RADIUS, TOOLKIT_COLOR_CARD, NULL, LIST_STROKE, 1 });
    if (!adapters) y += row_draw(canvas, "ic_fluent_wifi_off_24_regular", "No Wi-Fi adapter found. Use a network cable, or skip this page.", &row);
    for (int index = 0; index < state->count; index++) {
        const interface_t *interface = &state->interfaces[index];
        if (!interface->wireless) continue;
        char text[TEXT_CAPACITY];
        if (interface->running && interface->address[0]) snprintf(text, sizeof(text), "%s is connected · %s", interface->name, interface->address);
        else snprintf(text, sizeof(text), "%s found. Joining a Wi-Fi network from setup is not ready yet: use a cable, or skip this page.", interface->name);
        row.y = y;
        y += row_draw(canvas, interface->running ? "ic_fluent_wifi_1_24_regular" : "ic_fluent_wifi_off_24_regular", text, &row) + ROW_GAP;
    }
    float bottom = y + LIST_PADDING;
    if (bottom - top != list_height) toolkit_redraw_after(canvas, 0);
    list_height = bottom - top;
    return bottom;
}

static float info_card_draw(toolkit_canvas_t *canvas, const info_t *info, const toolkit_rectangle_t *area) {
    float text_x = area->x + INFO_PADDING_X + INFO_ICON_SIZE + INFO_GAP, text_width = area->x + area->width - INFO_PADDING_X - text_x;
    toolkit_text_t title = { info->title, text_x, area->y + INFO_PADDING_Y, TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, text_width };
    toolkit_text_t text = { info->text, text_x, 0, TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, text_width };
    float title_height = toolkit_text_height(canvas, &title);
    float height = 2 * INFO_PADDING_Y + title_height + INFO_TITLE_BOTTOM + toolkit_text_height(canvas, &text);
    toolkit_draw_box(canvas, &(toolkit_box_t){ { area->x, area->y, area->width, height }, CARD_RADIUS, TOOLKIT_COLOR_CARD, NULL, LIST_STROKE, 1 });
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ info->icon, { area->x + INFO_PADDING_X, area->y + INFO_PADDING_Y, INFO_ICON_SIZE, INFO_ICON_SIZE }, TOOLKIT_COLOR_TEXT_PRIMARY });
    toolkit_draw_text(canvas, &title);
    text.y = title.y + title_height + INFO_TITLE_BOTTOM;
    toolkit_draw_text(canvas, &text);
    return height;
}

/* The .network-side: what to do now, depending on the connection; returns the bottom. */
static float side_draw(toolkit_canvas_t *canvas, const network_state_t *state, const toolkit_rectangle_t *area) {
    static const info_t online = { "ic_fluent_shield_checkmark_24_regular", "You are already online",
                                   "The cable connection works, so you can just press Next." };
    static const info_t password = { "ic_fluent_wifi_lock_24_regular", "Where is the password?",
                                     "It is usually printed on a sticker on the bottom or the back of your router." };
    static const info_t offline = { "ic_fluent_router_24_regular", "No internet?",
                                    "Skip this page. The clock comes from the computer, and you can install apps later from Store." };
    const info_t *cards[3];
    int count = 0;
    if (state->internet) cards[count++] = &online;
    for (int index = 0; index < state->count; index++)
        if (state->interfaces[index].wireless) { cards[count++] = &password; break; }
    cards[count++] = &offline;
    float y = area->y;
    for (int index = 0; index < count; index++) y += info_card_draw(canvas, cards[index], &(toolkit_rectangle_t){ area->x, y, area->width, 0 }) + SIDE_GAP;
    return y - SIDE_GAP;
}

static void skip_button_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout) {
    const toolkit_rectangle_t *footer = &layout->footer;
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Skip for now" });
    if (toolkit_button(canvas, &(toolkit_button_t){ { footer->x + FOOTER_PADDING_X, footer->y + (footer->height - SKIP_HEIGHT) / 2, SKIP_WIDTH, SKIP_HEIGHT },
                                                    "Skip for now", NULL, TOOLKIT_BUTTON_STANDARD, 0, 0, 0, 0 })) {
        wizard->answers.network_skipped = 1;
        wizard->requested_step = setup_neighbour_step(wizard, 1);
    }
}

static void network_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout) {
    const toolkit_rectangle_t *body = &layout->body;
    network_state_t state;
    network_read(&state);
    float top = setup_scroll_begin(canvas, &page_scroll, body), column_width = body->width - SIDE_WIDTH - COLUMN_GAP, y = top;
    int wired = 0;
    for (int index = 0; index < state.count; index++) {
        if (state.interfaces[index].wireless) continue;
        y += wired_card_draw(canvas, &state, &state.interfaces[index], &(toolkit_rectangle_t){ body->x, y, column_width, 0 }) + CARD_BOTTOM;
        wired++;
    }
    if (!wired) y += wired_card_draw(canvas, &state, NULL, &(toolkit_rectangle_t){ body->x, y, column_width, 0 }) + CARD_BOTTOM;
    float left = wireless_draw(canvas, &state, &(toolkit_rectangle_t){ body->x, y, column_width, 0 });
    float right = side_draw(canvas, &state, &(toolkit_rectangle_t){ body->x + body->width - SIDE_WIDTH, top, SIDE_WIDTH, 0 });
    setup_scroll_end(canvas, &page_scroll, body, left > right ? left : right);
    skip_button_draw(canvas, wizard, layout);
    toolkit_redraw_after(canvas, REFRESH_INTERVAL);   /* cables, DHCP and the time server's answer come and go */
}

static void network_leave(setup_wizard_t *wizard) {
    network_state_t state;
    network_read(&state);
    if (state.internet) wizard->answers.network_skipped = 0;
}

const setup_page_t setup_page_network = {
    .title = "Connect to the internet",
    .lead = "Setup uses it to set the clock and download your apps. You can also skip this.",
    .draw = network_draw,
    .leave = network_leave,
};
