/* distribution/desktop/shell/size_text/size_text.c — sizes in binary units with Windows' unit names (docs/desktop/shell.md#shared-modules). */
#include "size_text/size_text.h"
#include <stdio.h>

#define KILOBYTE 1024.0

void size_text(uint64_t bytes, char *text, int capacity) {
    static const char *const units[] = { "KB", "MB", "GB", "TB" };
    if (bytes < 1024) { snprintf(text, (size_t)capacity, "%llu %s", (unsigned long long)bytes, bytes == 1 ? "byte" : "bytes"); return; }
    double value = (double)bytes / KILOBYTE;
    int unit = 0;
    while (value >= KILOBYTE && unit < 3) { value /= KILOBYTE; unit++; }
    if (value < 10 && unit > 0) snprintf(text, (size_t)capacity, "%.1f %s", value, units[unit]);
    else snprintf(text, (size_t)capacity, "%.0f %s", value + (unit == 0 ? 0.5 : 0), units[unit]);
}
