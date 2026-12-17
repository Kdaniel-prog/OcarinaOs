/* distribution/desktop/toolkit/icon.c — icons.pack lookup by binary search, nanosvg rasterization, hash-table cache. */
#define NANOSVG_IMPLEMENTATION
#define NANOSVGRAST_IMPLEMENTATION
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <nanosvg.h>
#include <nanosvgrast.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "icon.h"

#define PACK_MAGIC        "OCIP"
#define PACK_MAGIC_LENGTH 4
#define CACHE_CAPACITY    256u   /* a power of two: the hash is masked */
#define CACHE_FILL_LIMIT  (CACHE_CAPACITY * 3u / 4u)
#define SVG_DPI           96.0f
#define FNV_OFFSET        2166136261u
#define FNV_PRIME         16777619u
#define CHANNEL_MAXIMUM   255u

typedef struct {
    char     magic[PACK_MAGIC_LENGTH];
    uint32_t count;
} pack_header_t;

typedef struct {
    uint32_t name_offset;
    uint32_t svg_offset;
    uint32_t svg_length;
} pack_entry_t;

typedef struct {
    const char     *name;   /* points into the pack, so it lives as long as the library */
    int             size;
    uint32_t        color;
    pixman_image_t *image;
} cache_slot_t;

struct icon_library {
    const uint8_t      *pack;
    size_t              pack_size;
    const pack_entry_t *entries;
    uint32_t            count;
    NSVGrasterizer     *rasterizer;
    cache_slot_t        cache[CACHE_CAPACITY];
    uint32_t            cached;
};

static int pack_valid(const uint8_t *pack, size_t size) {
    const pack_header_t *header = (const pack_header_t *)pack;
    if (size < sizeof(*header) || memcmp(header->magic, PACK_MAGIC, PACK_MAGIC_LENGTH) != 0) return 0;
    if (header->count > (size - sizeof(*header)) / sizeof(pack_entry_t)) return 0;
    const pack_entry_t *entries = (const pack_entry_t *)(pack + sizeof(*header));
    for (uint32_t index = 0; index < header->count; index++) {
        const pack_entry_t *entry = &entries[index];
        if (entry->name_offset >= size || !memchr(pack + entry->name_offset, '\0', size - entry->name_offset)) return 0;
        if (entry->svg_offset >= size || entry->svg_length >= size - entry->svg_offset) return 0;
    }
    return 1;
}

icon_library_t *icon_library_open(const char *path) {
    int descriptor = open(path, O_RDONLY | O_CLOEXEC);
    if (descriptor < 0) return NULL;
    struct stat status;
    void *pack = fstat(descriptor, &status) == 0 && status.st_size > 0
        ? mmap(NULL, (size_t)status.st_size, PROT_READ, MAP_SHARED, descriptor, 0) : MAP_FAILED;
    close(descriptor);
    if (pack == MAP_FAILED) return NULL;
    icon_library_t *library = calloc(1, sizeof(*library));
    if (!library || !pack_valid(pack, (size_t)status.st_size) || !(library->rasterizer = nsvgCreateRasterizer())) {
        free(library);
        munmap(pack, (size_t)status.st_size);
        fprintf(stderr, "[icons] %s is not a valid icon pack\n", path);
        return NULL;
    }
    library->pack = pack;
    library->pack_size = (size_t)status.st_size;
    library->count = ((const pack_header_t *)pack)->count;
    library->entries = (const pack_entry_t *)(library->pack + sizeof(pack_header_t));
    return library;
}

static const pack_entry_t *entry_find(const icon_library_t *library, const char *name) {
    uint32_t low = 0, high = library->count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        int order = strcmp(name, (const char *)library->pack + library->entries[middle].name_offset);
        if (order == 0) return &library->entries[middle];
        if (order < 0) high = middle; else low = middle + 1;
    }
    return NULL;
}

/* Glyph icons keep only their coverage and take the requested colour. */
static uint32_t premultiplied_pixel(const uint8_t *rgba, uint32_t color) {
    uint32_t alpha = rgba[3], red = rgba[0], green = rgba[1], blue = rgba[2];
    if (color != ICON_KEEP_COLORS) {
        alpha = alpha * (color >> 24) / CHANNEL_MAXIMUM;
        red = (color >> 16) & CHANNEL_MAXIMUM;
        green = (color >> 8) & CHANNEL_MAXIMUM;
        blue = color & CHANNEL_MAXIMUM;
    }
    return alpha << 24 | (red * alpha / CHANNEL_MAXIMUM) << 16 | (green * alpha / CHANNEL_MAXIMUM) << 8 | blue * alpha / CHANNEL_MAXIMUM;
}

static pixman_image_t *icon_rasterize(icon_library_t *library, const pack_entry_t *entry, const icon_request_t *request) {
    char *text = strndup((const char *)library->pack + entry->svg_offset, entry->svg_length);
    NSVGimage *svg = text ? nsvgParse(text, "px", SVG_DPI) : NULL;
    free(text);
    int size = request->size;
    uint8_t *rgba = svg && svg->width > 0 && svg->height > 0 ? malloc((size_t)size * (size_t)size * 4) : NULL;
    pixman_image_t *image = rgba ? pixman_image_create_bits(PIXMAN_a8r8g8b8, size, size, NULL, size * 4) : NULL;
    if (image) {
        nsvgRasterize(library->rasterizer, svg, 0, 0, (float)size / fmaxf(svg->width, svg->height), rgba, size, size, size * 4);
        uint32_t *pixels = pixman_image_get_data(image);
        for (int index = 0; index < size * size; index++) pixels[index] = premultiplied_pixel(rgba + index * 4, request->color);
    }
    free(rgba);
    nsvgDelete(svg);
    return image;
}

static uint32_t cache_hash(const char *name, int size, uint32_t color) {
    uint32_t hash = FNV_OFFSET;
    for (const char *character = name; *character; character++) hash = (hash ^ (uint8_t)*character) * FNV_PRIME;
    hash = (hash ^ (uint32_t)size) * FNV_PRIME;
    return (hash ^ color) * FNV_PRIME;
}

/* The cache only grows with the icons the UI shows; when it fills up it starts again. */
static void cache_clear(icon_library_t *library) {
    for (uint32_t index = 0; index < CACHE_CAPACITY; index++)
        if (library->cache[index].image) pixman_image_unref(library->cache[index].image);
    memset(library->cache, 0, sizeof(library->cache));
    library->cached = 0;
}

pixman_image_t *icon_library_image(icon_library_t *library, const icon_request_t *request) {
    const pack_entry_t *entry = library && request->size > 0 ? entry_find(library, request->name) : NULL;
    if (!entry) return NULL;
    const char *name = (const char *)library->pack + entry->name_offset;
    uint32_t index = cache_hash(name, request->size, request->color) & (CACHE_CAPACITY - 1);
    for (cache_slot_t *slot = &library->cache[index]; slot->image; slot = &library->cache[index]) {
        if (slot->name == name && slot->size == request->size && slot->color == request->color) return slot->image;
        index = (index + 1) & (CACHE_CAPACITY - 1);
    }
    pixman_image_t *image = icon_rasterize(library, entry, request);
    if (!image) return NULL;
    if (library->cached >= CACHE_FILL_LIMIT) {
        cache_clear(library);
        index = cache_hash(name, request->size, request->color) & (CACHE_CAPACITY - 1);
    }
    library->cache[index] = (cache_slot_t){ name, request->size, request->color, image };
    library->cached++;
    return image;
}
