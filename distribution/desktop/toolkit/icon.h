/* distribution/desktop/toolkit/icon.h — Fluent icons from icons.pack, rasterized by nanosvg and cached (docs/desktop/compositor.md). */
#pragma once
#include <pixman.h>
#include <stdint.h>

#define ICON_PACK_PATH "/usr/share/ocarina/icons.pack"
#define ICON_KEEP_COLORS 0u

typedef struct icon_library icon_library_t;

typedef struct {
    const char *name;    /* "ic_fluent_search_20_regular" */
    int         size;    /* device pixels, square */
    uint32_t    color;   /* 0xAARRGGBB for glyph icons, ICON_KEEP_COLORS for colour icons */
} icon_request_t;

icon_library_t *icon_library_open(const char *path);
/* The cached image (premultiplied ARGB, owned by the library), or NULL for an unknown icon. */
pixman_image_t *icon_library_image(icon_library_t *library, const icon_request_t *request);
