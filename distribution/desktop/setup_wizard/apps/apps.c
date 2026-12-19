/* distribution/desktop/setup_wizard/apps/apps.c — the app catalogue of the apps page; sizes are the packages' approximate sizes until the package manager (U2) reports them. */
#include "apps.h"
#include <stdio.h>

const setup_app_t setup_apps[] = {
    { "chrome", "Google Chrome", "Chrome", "Web browser", "ic_fluent_globe_24_color", 112, 380, 0xFF4CC2FFu, 1 },
    { "steam", "Steam", "Steam", "Game store and launcher", "ic_fluent_game_chat_20_color", 310, 720, 0xFF8C52FFu, 1 },
    { "vlc", "VLC media player", "VLC", "Plays almost any video and music file", "ic_fluent_video_24_color", 48, 200, 0xFF00C8AAu, 1 },
    { "libreoffice", "LibreOffice", "LibreOffice", "Documents, spreadsheets and presentations; opens Word and Excel files",
      "ic_fluent_document_text_24_color", 390, 1100, 0xFFFFC83Du, 0 },
};

const int setup_app_count = sizeof(setup_apps) / sizeof(setup_apps[0]);

static int chosen(unsigned apps, int index) {
    return (apps >> index) & 1u;
}

unsigned setup_apps_recommended(void) {
    unsigned apps = 0;
    for (int index = 0; index < setup_app_count; index++)
        if (setup_apps[index].recommended) apps |= 1u << index;
    return apps;
}

int setup_apps_count(unsigned apps) {
    int count = 0;
    for (int index = 0; index < setup_app_count; index++) count += chosen(apps, index);
    return count;
}

unsigned setup_apps_download_megabytes(unsigned apps) {
    unsigned megabytes = 0;
    for (int index = 0; index < setup_app_count; index++)
        if (chosen(apps, index)) megabytes += setup_apps[index].download_megabytes;
    return megabytes;
}

unsigned setup_apps_disk_megabytes(unsigned apps) {
    unsigned megabytes = 0;
    for (int index = 0; index < setup_app_count; index++)
        if (chosen(apps, index)) megabytes += setup_apps[index].disk_megabytes;
    return megabytes;
}

void setup_apps_names(unsigned apps, char *buffer, size_t capacity) {
    size_t length = 0;
    buffer[0] = '\0';
    for (int index = 0; index < setup_app_count && length < capacity; index++) {
        if (!chosen(apps, index)) continue;
        int written = snprintf(buffer + length, capacity - length, "%s%s", length ? ", " : "", setup_apps[index].short_name);
        if (written < 0) return;
        length += (size_t)written;
    }
}
