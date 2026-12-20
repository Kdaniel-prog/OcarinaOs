/* distribution/desktop/settings/pages/about/about.c — System › About: the system, the processor, the memory and the edition. */
#include "settings/settings.h"
#include "processor_name/processor_name.h"
#include "settings_file/settings_file.h"
#include <stdio.h>
#include <string.h>
#include <sys/utsname.h>
#include <unistd.h>

#define KILOBYTES_PER_GIGABYTE (1024.0 * 1024.0)

/* The value after "<key>" and its colon in a /proc file, such as "MemTotal" in /proc/meminfo. */
static int proc_value(const char *path, const char *key, char *value, size_t capacity) {
    FILE *file = fopen(path, "re");
    char line[256];
    int found = -1;
    while (file && found < 0 && fgets(line, sizeof(line), file)) {
        if (strncmp(line, key, strlen(key)) != 0) continue;
        const char *colon = strchr(line, ':');
        if (!colon) continue;
        for (colon++; *colon == ' ' || *colon == '\t'; colon++) {}
        snprintf(value, capacity, "%s", colon);
        value[strcspn(value, "\n")] = 0;
        found = 0;
    }
    if (file) fclose(file);
    return found;
}

void about_page_draw(page_t *page) {
    char text[160], memory[64], edition[32] = "personal";
    struct utsname system;
    page_section(page, "Device specifications");
    if (gethostname(text, sizeof(text)) < 0) snprintf(text, sizeof(text), "ocarina");
    page_row(page, "ic_fluent_laptop_20_regular", "Device name", text);
    processor_name_read(text, sizeof(text));
    if (!text[0]) snprintf(text, sizeof(text), "Unknown processor");
    page_row(page, "ic_fluent_data_area_32_color", "Processor", text);
    if (proc_value("/proc/meminfo", "MemTotal", memory, sizeof(memory)) == 0) {
        double gigabytes = 0;
        sscanf(memory, "%lf", &gigabytes);
        snprintf(text, sizeof(text), "%.1f GB", gigabytes / KILOBYTES_PER_GIGABYTE);
    } else snprintf(text, sizeof(text), "Unknown");
    page_row(page, "ic_fluent_apps_20_regular", "Installed memory", text);
    page_section(page, "System");
    settings_file_get("/etc/ocarina/edition.conf", "edition", edition, sizeof(edition));
    snprintf(text, sizeof(text), "OcarinaOs %s", strcmp(edition, "work") == 0 ? "for work" : "Personal");
    page_row(page, "ic_fluent_settings_24_regular", "Edition", text);
    if (uname(&system) == 0) snprintf(text, sizeof(text), "%.40s %.64s (%.32s)", system.sysname, system.release, system.machine);
    page_row(page, "ic_fluent_info_20_regular", "Kernel", text);
}
