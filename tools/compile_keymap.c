/* tools/compile_keymap.c — host tool: writes the full xkb keymap of a layout, so the ISO needs no xkb data (docs/desktop/compositor.md). */
#include <stdio.h>
#include <stdlib.h>
#include <xkbcommon/xkbcommon.h>

int main(int argument_count, char **arguments) {
    if (argument_count != 3) { fprintf(stderr, "usage: %s <layout> <output.xkb>\n", arguments[0]); return 2; }
    struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_ENVIRONMENT_NAMES);
    struct xkb_rule_names names = { .rules = "evdev", .model = "pc105", .layout = arguments[1] };
    struct xkb_keymap *keymap = context ? xkb_keymap_new_from_names(context, &names, XKB_KEYMAP_COMPILE_NO_FLAGS) : NULL;
    char *text = keymap ? xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1) : NULL;
    FILE *output = text ? fopen(arguments[2], "w") : NULL;
    if (!output) { fprintf(stderr, "cannot compile layout %s\n", arguments[1]); return 1; }
    fputs(text, output);
    free(text);
    return fclose(output) == 0 ? 0 : 1;
}
