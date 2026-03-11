#include "perm.h"
#include "caps.h"
#include "../../hal/fb.h"
#include "../../hal/serial.h"
#include "../../hal/kbd.h"
#include "../sched/process.h"

void perm_init(void) {
    serial_puts("[PERM] Permission subsystem initialized.\n");
}

int perm_request(process_t *proc, cap_t cap, const char *app_name) {
    const char *cname = cap_name(cap);

    // Serial log
    serial_puts("[PERM] \"");
    serial_puts(app_name ? app_name : "app");
    serial_puts("\" requests: ");
    serial_puts(cname);
    serial_puts("\n");

    // Framebuffer permission popup
    fb_set_color(FB_COL_YELLOW, FB_COL_BG);
    fb_puts("\n  +------------------------------------------+\n");
    fb_puts("  |        PERMISSION REQUEST                |\n");
    fb_puts("  +------------------------------------------+\n");
    fb_set_color(FB_COL_FG, FB_COL_BG);
    fb_puts("  App : ");
    fb_puts(app_name ? app_name : "Unknown");
    fb_puts("\n  Cap : ");
    fb_puts(cname);
    fb_set_color(FB_COL_YELLOW, FB_COL_BG);
    fb_puts("\n  [Y] Allow   [N] Deny  > ");
    fb_set_color(FB_COL_FG, FB_COL_BG);

    // Wait for Y or N
    int c;
    do { c = kbd_getc(); } while (c != 'y' && c != 'Y' && c != 'n' && c != 'N');

    if (c == 'y' || c == 'Y') {
        cap_grant(proc, cap);
        fb_set_color(FB_COL_GREEN, FB_COL_BG);
        fb_puts("Allowed\n");
        fb_set_color(FB_COL_FG, FB_COL_BG);
        serial_puts("[PERM] Allowed.\n");
        return 1;
    } else {
        fb_set_color(FB_COL_RED, FB_COL_BG);
        fb_puts("Denied\n");
        fb_set_color(FB_COL_FG, FB_COL_BG);
        serial_puts("[PERM] Denied.\n");
        return 0;
    }
}
