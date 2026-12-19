/* distribution/desktop/setup_wizard/apps/apps.h — the apps page's catalogue: the apps the first start installs (docs/desktop/setup-wizard.md#apps). */
#pragma once
#include "toolkit.h"
#include <stddef.h>

typedef struct {
    const char     *identifier;           /* its key in /etc/ocarina/apps.conf */
    const char     *name, *short_name;    /* "Google Chrome" on its card, "Chrome" in lists */
    const char     *description, *icon;
    unsigned        download_megabytes, disk_megabytes;
    toolkit_color_t color;                /* its dot in the download summary */
    int             recommended;          /* ticked until the user changes it */
} setup_app_t;

extern const setup_app_t setup_apps[];
extern const int setup_app_count;

/* The answer bits of the recommended apps. */
unsigned setup_apps_recommended(void);
int      setup_apps_count(unsigned apps);
/* Download and installed size of the chosen apps, in megabytes. */
unsigned setup_apps_download_megabytes(unsigned apps);
unsigned setup_apps_disk_megabytes(unsigned apps);
/* "Chrome, Steam, VLC": the short names of the chosen apps, cut to capacity. */
void     setup_apps_names(unsigned apps, char *buffer, size_t capacity);
