/* distribution/desktop/toolkit/vector.c — SVG drawings parsed once by nanosvg and drawn into images, each shape painted by the caller (docs/desktop/compositor.md#toolkit). */
#include "toolkit_private.h"
#include <nanosvg.h>
#include <nanosvgrast.h>
#include <stdlib.h>

#define SVG_DPI          96.0f
#define BYTES_PER_PIXEL  4
#define CHANNEL_MAXIMUM  255u

typedef struct {
    NSVGpaint     fill, stroke;
    float         stroke_width;
    unsigned char flags;
} shape_paint_t;

struct toolkit_vector {
    NSVGimage      *drawing;
    NSVGrasterizer *rasterizer;
    shape_paint_t  *original;          /* each shape's paint from the file, restored after every draw */
};

toolkit_vector_t *toolkit_vector_open(const char *path) {
    toolkit_vector_t *vector = calloc(1, sizeof(*vector));
    if (!vector) return NULL;
    vector->drawing = nsvgParseFromFile(path, "px", SVG_DPI);
    vector->rasterizer = nsvgCreateRasterizer();
    size_t count = 0;
    for (NSVGshape *shape = vector->drawing ? vector->drawing->shapes : NULL; shape; shape = shape->next) count++;
    vector->original = count ? calloc(count, sizeof(*vector->original)) : NULL;
    if (!vector->drawing || !vector->rasterizer || !vector->original) {
        if (vector->drawing) nsvgDelete(vector->drawing);
        if (vector->rasterizer) nsvgDeleteRasterizer(vector->rasterizer);
        free(vector->original);
        free(vector);
        return NULL;
    }
    size_t index = 0;
    for (NSVGshape *shape = vector->drawing->shapes; shape; shape = shape->next, index++)
        vector->original[index] = (shape_paint_t){ shape->fill, shape->stroke, shape->strokeWidth, shape->flags };
    return vector;
}

void toolkit_vector_size(const toolkit_vector_t *vector, float *width, float *height) {
    *width = vector->drawing->width;
    *height = vector->drawing->height;
}

/* nanosvg keeps 0xAABBGGRR; the toolkit 0xAARRGGBB. The swap is its own inverse. */
static uint32_t red_blue_swapped(uint32_t color) {
    return (color & 0xFF00FF00u) | (color >> 16 & 0xFFu) | (color & 0xFFu) << 16;
}

static toolkit_color_t paint_color(const NSVGpaint *paint) {
    return paint->type == NSVG_PAINT_COLOR ? red_blue_swapped(paint->color) : 0;
}

static NSVGpaint nanosvg_paint(toolkit_color_t color) {
    NSVGpaint paint = { .type = color ? NSVG_PAINT_COLOR : NSVG_PAINT_NONE };
    paint.color = red_blue_swapped(color);
    return paint;
}

static void shapes_paint(toolkit_vector_t *vector, const toolkit_vector_style_t *style) {
    size_t index = 0;
    for (NSVGshape *shape = vector->drawing->shapes; shape; shape = shape->next, index++) {
        const shape_paint_t *original = &vector->original[index];
        toolkit_vector_paint_t paint = { paint_color(&original->fill), paint_color(&original->stroke), original->stroke_width };
        int shown = (original->flags & NSVG_FLAGS_VISIBLE) && style->paint(shape->id, &paint, style->context);
        shape->fill = nanosvg_paint(paint.fill);
        shape->stroke = nanosvg_paint(paint.stroke);
        shape->strokeWidth = paint.stroke_width;
        shape->flags = shown ? NSVG_FLAGS_VISIBLE : 0;
    }
}

static void shapes_restore(toolkit_vector_t *vector) {
    size_t index = 0;
    for (NSVGshape *shape = vector->drawing->shapes; shape; shape = shape->next, index++) {
        const shape_paint_t *original = &vector->original[index];
        shape->fill = original->fill;
        shape->stroke = original->stroke;
        shape->strokeWidth = original->stroke_width;
        shape->flags = original->flags;
    }
}

/* nanosvg writes straight RGBA; pixman wants premultiplied ARGB in native order. */
static void pixels_premultiply(uint8_t *rgba, size_t count) {
    uint32_t *pixels = (uint32_t *)rgba;
    for (size_t index = 0; index < count; index++, rgba += BYTES_PER_PIXEL) {
        uint32_t alpha = rgba[3];
        pixels[index] = alpha << 24 | (rgba[0] * alpha / CHANNEL_MAXIMUM) << 16 | (rgba[1] * alpha / CHANNEL_MAXIMUM) << 8 | rgba[2] * alpha / CHANNEL_MAXIMUM;
    }
}

void toolkit_vector_draw(toolkit_image_t *image, toolkit_vector_t *vector, const toolkit_vector_style_t *style) {
    pixman_image_t *target = image->pixels;
    int width = pixman_image_get_width(target), height = pixman_image_get_height(target);
    uint8_t *rgba = malloc((size_t)width * (size_t)height * BYTES_PER_PIXEL);
    if (!rgba || style->view.width <= 0) { free(rgba); return; }
    float scale = (float)width / style->view.width;
    shapes_paint(vector, style);
    nsvgRasterize(vector->rasterizer, vector->drawing, -style->view.x * scale, -style->view.y * scale, scale, rgba, width, height, width * BYTES_PER_PIXEL);
    shapes_restore(vector);
    pixels_premultiply(rgba, (size_t)width * (size_t)height);
    pixman_image_t *layer = pixman_image_create_bits(PIXMAN_a8r8g8b8, width, height, (uint32_t *)rgba, width * BYTES_PER_PIXEL);
    if (layer) {
        pixman_image_composite32(PIXMAN_OP_OVER, layer, NULL, target, 0, 0, 0, 0, 0, 0, width, height);
        pixman_image_unref(layer);
    }
    free(rgba);
}
