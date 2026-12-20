/* distribution/desktop/shell/taskbar/tray/tray.c — keyboard layout, network state and clock; inotify and netlink wake it, nothing polls. */
#include "tray.h"
#include <ctype.h>
#include <dirent.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define ACTIVE_LAYOUT_FILE  "/run/ocarina/keyboard-layout"
#define KEYBOARD_FILE       "/etc/ocarina/keyboard.conf"
#define NETWORK_DIRECTORY   "/sys/class/net"
#define LINE_CAPACITY       256
#define PATH_CAPACITY       320
#define NOTIFY_BUFFER       4096
#define BUTTON_HEIGHT       44.0f
#define BUTTON_PADDING      10.0f
#define BUTTON_RADIUS       4.0f
#define BUTTON_HOVER        0x12FFFFFFu
#define BUTTON_PRESSED      0x08FFFFFFu
#define TRAY_ICON_SIZE      16.0f
#define CLOCK_TEXT_SIZE     12.0f
#define LAYOUT_TEXT_SIZE    12.0f
#define TRAY_GAP            2.0f
#define RIGHT_PADDING       10.0f
#define SECONDS_PER_MINUTE  60
#define MILLISECONDS_PER_SECOND 1000

/* The first line of a file without its newline; 0, or -1 when it cannot be read. */
static int first_line(const char *path, char *line, size_t capacity) {
    FILE *file = fopen(path, "re");
    if (!file) return -1;
    int found = fgets(line, (int)capacity, file) != NULL;
    fclose(file);
    if (!found) return -1;
    line[strcspn(line, "\r\n")] = 0;
    return 0;
}

/* "hu-101_qwerty_comma_dead" shows as "HU": the layout without its variant. */
static void layout_label(const char *name, char *label, size_t capacity) {
    size_t length = 0;
    for (; name[length] && name[length] != '-' && name[length] != ',' && length + 1 < capacity; length++)
        label[length] = (char)toupper((unsigned char)name[length]);
    label[length] = 0;
}

static void layout_read(tray_t *tray) {
    char line[LINE_CAPACITY] = "us";
    if (first_line(ACTIVE_LAYOUT_FILE, line, sizeof(line)) < 0) {
        FILE *file = fopen(KEYBOARD_FILE, "re");
        char entry[LINE_CAPACITY];
        while (file && fgets(entry, sizeof(entry), file))
            if (strncmp(entry, "layout=", 7) == 0) { snprintf(line, sizeof(line), "%s", entry + 7); line[strcspn(line, "\r\n")] = 0; }
        if (file) fclose(file);
    }
    layout_label(line, tray->layout, sizeof(tray->layout));
}

/* Connected when an adapter other than loopback is up; a wireless one shows the Wi-Fi icon. */
static void network_read(tray_t *tray) {
    tray->network = TRAY_NETWORK_NONE;
    DIR *directory = opendir(NETWORK_DIRECTORY);
    if (!directory) return;
    struct dirent *entry;
    while ((entry = readdir(directory))) {
        if (entry->d_name[0] == '.' || strcmp(entry->d_name, "lo") == 0) continue;
        char path[PATH_CAPACITY], state[LINE_CAPACITY];
        snprintf(path, sizeof(path), NETWORK_DIRECTORY "/%s/operstate", entry->d_name);
        if (first_line(path, state, sizeof(state)) < 0 || strcmp(state, "up") != 0) continue;
        snprintf(path, sizeof(path), NETWORK_DIRECTORY "/%s/wireless", entry->d_name);
        tray->network = access(path, F_OK) == 0 ? TRAY_NETWORK_WIRELESS : TRAY_NETWORK_WIRED;
        if (tray->network == TRAY_NETWORK_WIRED) break;
    }
    closedir(directory);
}

/* Init's PID files and other settings land in the same folders: only a changed layout or clock format redraws. */
static int files_changed(int descriptor, void *context) {
    char buffer[NOTIFY_BUFFER] __attribute__((aligned(__alignof__(struct inotify_event))));
    while (read(descriptor, buffer, sizeof(buffer)) > 0) {}
    tray_t *tray = context;
    char layout[TRAY_LAYOUT_CAPACITY];
    clock_format_t clock = tray->clock;
    snprintf(layout, sizeof(layout), "%s", tray->layout);
    layout_read(tray);
    clock_format_read(&tray->clock);
    return strcmp(layout, tray->layout) != 0 || clock.clock_24_hour != tray->clock.clock_24_hour ||
           strcmp(clock.date_format, tray->clock.date_format) != 0;
}

/* Every address and link event of every adapter arrives here; only a changed tray icon redraws. */
static int network_changed(int descriptor, void *context) {
    char buffer[NOTIFY_BUFFER];
    while (recv(descriptor, buffer, sizeof(buffer), MSG_DONTWAIT) > 0) {}
    tray_t *tray = context;
    tray_network_t network = tray->network;
    network_read(tray);
    return tray->network != network;
}

static int netlink_open(void) {
    int descriptor = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_ROUTE);
    struct sockaddr_nl address = { .nl_family = AF_NETLINK, .nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR | RTMGRP_IPV6_IFADDR };
    if (descriptor >= 0 && bind(descriptor, (struct sockaddr *)&address, sizeof(address)) < 0) { close(descriptor); descriptor = -1; }
    return descriptor;
}

int tray_initialize(tray_t *tray, toolkit_window_t *window) {
    layout_read(tray);
    clock_format_read(&tray->clock);
    network_read(tray);
    tray->watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (tray->watch >= 0) {
        inotify_add_watch(tray->watch, "/run/ocarina", IN_CLOSE_WRITE | IN_MOVED_TO);
        inotify_add_watch(tray->watch, "/etc/ocarina", IN_CLOSE_WRITE | IN_MOVED_TO);
        toolkit_window_add_source(window, &(toolkit_source_t){ tray->watch, files_changed, tray });
    }
    tray->netlink = netlink_open();
    if (tray->netlink >= 0) toolkit_window_add_source(window, &(toolkit_source_t){ tray->netlink, network_changed, tray });
    return 0;
}

/* A tray button: hover and press shading; returns 1 when clicked. */
static int tray_button(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area, const char *name) {
    toolkit_next(canvas, &(toolkit_next_t){ name, 0, TOOLKIT_ROLE_BUTTON });
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ *area, TOOLKIT_REGION_FOCUSABLE, NULL, 0 });
    toolkit_color_t fill = (state & TOOLKIT_PRESSED) ? BUTTON_PRESSED : (state & TOOLKIT_HOVERED) ? BUTTON_HOVER : 0;
    if (fill) toolkit_draw_box(canvas, &(toolkit_box_t){ *area, BUTTON_RADIUS, fill, NULL, 0, 0 });
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, area, BUTTON_RADIUS);
    return (state & TOOLKIT_ACTIVATED) != 0;
}

static float clock_draw(toolkit_canvas_t *canvas, const tray_t *tray, float right, float top, tray_action_t *action) {
    time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    char time_line[32], date_line[32], spoken[80];
    clock_format_time(&tray->clock, &local, time_line, sizeof(time_line));
    clock_format_date(&tray->clock, &local, date_line, sizeof(date_line));
    toolkit_text_t time_style = { time_line, 0, 0, CLOCK_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    toolkit_text_t date_style = { date_line, 0, 0, CLOCK_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    float time_width = toolkit_text_width(canvas, &time_style), date_width = toolkit_text_width(canvas, &date_style);
    float text_width = time_width > date_width ? time_width : date_width, width = text_width + 2 * BUTTON_PADDING;
    toolkit_rectangle_t area = { right - width, top, width, BUTTON_HEIGHT };
    snprintf(spoken, sizeof(spoken), "%s, %s", time_line, date_line);
    if (tray_button(canvas, &area, spoken)) *action = TRAY_ACTION_CLOCK;
    float line = toolkit_text_line_height(canvas, CLOCK_TEXT_SIZE), text_right = area.x + area.width - BUTTON_PADDING;
    float y = top + (BUTTON_HEIGHT - 2 * line) / 2;
    time_style.x = text_right - time_width;
    time_style.y = y;
    date_style.x = text_right - date_width;
    date_style.y = y + line;
    toolkit_draw_text(canvas, &time_style);
    toolkit_draw_text(canvas, &date_style);
    toolkit_redraw_after(canvas, (SECONDS_PER_MINUTE - local.tm_sec) * MILLISECONDS_PER_SECOND);
    return area.x;
}

static const char *network_icon(tray_network_t network) {
    if (network == TRAY_NETWORK_WIRED) return "ic_fluent_network_adapter_16_regular";
    if (network == TRAY_NETWORK_WIRELESS) return "ic_fluent_wifi_1_20_regular";
    return "ic_fluent_plug_disconnected_20_regular";
}

static const char *network_name(tray_network_t network) {
    if (network == TRAY_NETWORK_WIRED) return "Network: connected by cable";
    if (network == TRAY_NETWORK_WIRELESS) return "Network: connected by Wi-Fi";
    return "Network: not connected";
}

float tray_draw(toolkit_canvas_t *canvas, tray_t *tray, const toolkit_rectangle_t *row, tray_action_t *action) {
    float top = row->y + (row->height - BUTTON_HEIGHT) / 2;
    *action = TRAY_ACTION_NONE;
    if (tray->netlink < 0) network_read(tray);
    float right = clock_draw(canvas, tray, row->x + row->width - RIGHT_PADDING, top, action) - TRAY_GAP;
    toolkit_rectangle_t network = { right - TRAY_ICON_SIZE - 2 * BUTTON_PADDING, top, TRAY_ICON_SIZE + 2 * BUTTON_PADDING, BUTTON_HEIGHT };
    if (tray_button(canvas, &network, network_name(tray->network))) *action = TRAY_ACTION_NETWORK;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ network_icon(tray->network),
                                                 { network.x + BUTTON_PADDING, top + (BUTTON_HEIGHT - TRAY_ICON_SIZE) / 2, TRAY_ICON_SIZE, TRAY_ICON_SIZE },
                                                 TOOLKIT_COLOR_TEXT_PRIMARY });
    right = network.x - TRAY_GAP;
    toolkit_text_t label = { tray->layout, 0, 0, LAYOUT_TEXT_SIZE, TOOLKIT_WEIGHT_MEDIUM, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    float label_width = toolkit_text_width(canvas, &label);
    toolkit_rectangle_t layout = { right - label_width - 2 * BUTTON_PADDING, top, label_width + 2 * BUTTON_PADDING, BUTTON_HEIGHT };
    char spoken[48];
    snprintf(spoken, sizeof(spoken), "Keyboard layout %s", tray->layout);
    if (tray_button(canvas, &layout, spoken)) *action = TRAY_ACTION_KEYBOARD;
    label.x = layout.x + BUTTON_PADDING;
    label.y = top + (BUTTON_HEIGHT - toolkit_text_line_height(canvas, LAYOUT_TEXT_SIZE)) / 2;
    toolkit_draw_text(canvas, &label);
    return layout.x;
}
