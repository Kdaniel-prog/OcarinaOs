/* distribution/desktop/shell/settings_pages/settings_pages.c — the Settings pages, shared by Settings and search (docs/desktop/shell.md#settings-pages). */
#include "settings_pages/settings_pages.h"
#include <string.h>

const settings_page_entry_t settings_pages[SETTINGS_PAGE_COUNT] = {
    { "display", "Display", "ic_fluent_desktop_20_regular", "screen scale size text resolution system" },
    { "network", "Network & internet", "ic_fluent_wifi_1_20_regular", "ethernet wi-fi wifi address ip internet adapter" },
    { "date-time", "Time & language", "ic_fluent_clock_20_regular", "clock date time keyboard layout language 24-hour" },
    { "accessibility", "Accessibility", "ic_fluent_accessibility_20_regular", "read aloud voice speech contrast motion text size" },
    { "about", "About", "ic_fluent_info_20_regular", "device name processor memory version edition kernel" },
};

int settings_page_matches(const settings_page_entry_t *entry, const char *query) {
    return !query[0] || strcasestr(entry->title, query) || strcasestr(entry->keywords, query);
}
