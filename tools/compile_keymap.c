/* tools/compile_keymap.c — host tool: writes the full gzip-compressed xkb keymap of a layout, so the ISO needs no xkb data (docs/desktop/compositor.md#keyboard-layouts). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xkbcommon/xkbcommon.h>
#include <zlib.h>

#define NAME_CAPACITY 64

/* "hu-101_qwerty_comma_dead" is layout "hu" with variant "101_qwerty_comma_dead"; xkb layout names have no '-'. */
static struct xkb_keymap *keymap_compile(struct xkb_context *context, const char *name) {
    char layout[NAME_CAPACITY];
    snprintf(layout, sizeof(layout), "%s", name);
    char *separator = strchr(layout, '-');
    if (separator) *separator = 0;
    struct xkb_rule_names names = { .rules = "evdev", .model = "pc105", .layout = layout, .variant = separator ? separator + 1 : NULL };
    return xkb_keymap_new_from_names(context, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
}

int main(int argument_count, char **arguments) {
    if (argument_count != 3) { fprintf(stderr, "usage: %s <layout>[-<variant>] <output.xkb.gz>\n", arguments[0]); return 2; }
    struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_ENVIRONMENT_NAMES);
    struct xkb_keymap *keymap = context ? keymap_compile(context, arguments[1]) : NULL;
    char *text = keymap ? xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1) : NULL;
    gzFile output = text ? gzopen(arguments[2], "wb9") : NULL;
    if (!output) { fprintf(stderr, "cannot compile layout %s\n", arguments[1]); return 1; }
    int written = gzputs(output, text) == (int)strlen(text);
    free(text);
    return gzclose(output) == Z_OK && written ? 0 : 1;
}
