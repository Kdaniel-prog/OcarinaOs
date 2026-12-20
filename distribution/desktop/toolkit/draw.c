/* distribution/desktop/toolkit/draw.c — rounded boxes with anti-aliased corners, gradients and icons, drawn with pixman. */
#include "toolkit_private.h"
#include <math.h>
#include <string.h>

#define CHANNEL_MAXIMUM     255u
#define CHANNEL_TO_16_BITS  257u
#define CORNER_HASH_PRIME   31u
#define GRADIENT_STOP_LIMIT 8
#define WALLPAPER_ANGLE     160.0f
#define DEGREES_PER_HALF_TURN 180.0f
#define WALLPAPER_GLOW_STOPS 2
#define DASH_LENGTH         4.0f   /* logical pixels of each dash and each gap */
#define RGB_MASK            0x00FFFFFFu
#define OPAQUE_ENOUGH       0xC0u            /* fills at least this opaque stay visible in high contrast */
#define CONTRAST_BACKGROUND 0xFF000000u      /* Windows "Aquatic" high-contrast theme, with a black desktop */
#define CONTRAST_SURFACE    0xFF202020u
#define CONTRAST_TEXT       0xFFFFFFFFu
#define CONTRAST_LINK       0xFF75E9FCu
#define CONTRAST_SELECTED   0xFF8EE3F0u
#define CONTRAST_ON_SELECTED 0xFF263B50u
#define CONTRAST_STROKE_MINIMUM 2.0f
#define GRAPH_FILL_ALPHA    0x38u            /* 22% */
#define GRAPH_LINE_WIDTH    1.2f

typedef struct {
    float                   x, y, radius_x, radius_y;
    toolkit_gradient_stop_t stops[WALLPAPER_GLOW_STOPS];
} wallpaper_glow_t;

static const toolkit_gradient_stop_t wallpaper_base[] = { { 0, 0xFF07111F }, { 0.45f, 0xFF0B1A33 }, { 1, 0xFF120A2A } };

/* Painted bottom first: CSS lists the top layer first. */
static const wallpaper_glow_t wallpaper_glows[] = {
    { 0.55f, 0.65f, 0.365f, 0.463f, { { 0, 0x5900C8AA }, { 0.65f, 0x0000C8AA } } },
    { 0.18f, 0.85f, 0.469f, 0.556f, { { 0, 0x8C8C52FF }, { 0.6f, 0x008C52FF } } },
    { 0.78f, 0.18f, 0.625f, 0.648f, { { 0, 0x8C4CC2FF }, { 0.6f, 0x004CC2FF } } },
};

typedef struct {
    int x0, y0, x1, y1;
} device_box_t;

typedef struct {
    pixman_image_t *source, *mask;
    int             mask_x, mask_y;
    device_box_t    box;
} piece_t;

typedef struct {
    pixman_image_t *source;
    device_box_t    box;
    int             radius, stroke;   /* device pixels; stroke 0 fills the shape */
    int             dash;             /* device pixels of each dash and gap on the straight edges, 0: solid */
} rounded_shape_t;

static uint16_t premultiplied_channel(uint32_t channel, uint32_t alpha) {
    return (uint16_t)(channel * alpha * CHANNEL_TO_16_BITS / CHANNEL_MAXIMUM);
}

pixman_color_t toolkit_pixman_color(toolkit_color_t color) {
    uint32_t alpha = color >> 24;
    return (pixman_color_t){
        premultiplied_channel((color >> 16) & 0xFF, alpha), premultiplied_channel((color >> 8) & 0xFF, alpha),
        premultiplied_channel(color & 0xFF, alpha), (uint16_t)(alpha * CHANNEL_TO_16_BITS),
    };
}

static pixman_color_t straight_color(toolkit_color_t color) {
    return (pixman_color_t){
        (uint16_t)(((color >> 16) & 0xFF) * CHANNEL_TO_16_BITS), (uint16_t)(((color >> 8) & 0xFF) * CHANNEL_TO_16_BITS),
        (uint16_t)((color & 0xFF) * CHANNEL_TO_16_BITS), (uint16_t)((color >> 24) * CHANNEL_TO_16_BITS),
    };
}

static int is_accent(toolkit_color_t color) {
    return (color & RGB_MASK) == (TOOLKIT_COLOR_ACCENT & RGB_MASK);
}

/* High contrast: solid surfaces and the accent stay, see-through tints and overlays go (docs/desktop/compositor.md#high-contrast). */
static toolkit_color_t fill_color(const toolkit_canvas_t *canvas, toolkit_color_t color) {
    if (!canvas->window->high_contrast || !(color >> 24)) return color;
    if ((color >> 24) < OPAQUE_ENOUGH) return 0;
    return is_accent(color) ? CONTRAST_SELECTED : CONTRAST_SURFACE;
}

static toolkit_color_t stroke_color(const toolkit_canvas_t *canvas, toolkit_color_t color) {
    if (!canvas->window->high_contrast || !(color >> 24)) return color;
    return is_accent(color) ? CONTRAST_LINK : CONTRAST_TEXT;
}

toolkit_color_t toolkit_text_color(const toolkit_canvas_t *canvas, toolkit_color_t color) {
    if (!canvas->window->high_contrast) return color;
    if (color == TOOLKIT_COLOR_TEXT_ON_ACCENT) return CONTRAST_ON_SELECTED;
    return is_accent(color) ? CONTRAST_LINK : CONTRAST_TEXT;
}

static device_box_t device_box(const toolkit_canvas_t *canvas, const toolkit_rectangle_t *area) {
    float scale = canvas->scale;
    return (device_box_t){
        (int)lroundf(area->x * scale), (int)lroundf(area->y * scale),
        (int)lroundf((area->x + area->width) * scale), (int)lroundf((area->y + area->height) * scale),
    };
}

static void paint(toolkit_canvas_t *canvas, const piece_t *piece) {
    int width = piece->box.x1 - piece->box.x0, height = piece->box.y1 - piece->box.y0;
    if (width <= 0 || height <= 0) return;
    pixman_image_composite32(PIXMAN_OP_OVER, piece->source, piece->mask, canvas->image, piece->box.x0, piece->box.y0,
                             piece->mask_x, piece->mask_y, piece->box.x0, piece->box.y0, width, height);
}

static float clamped_coverage(float value) {
    return value < 0 ? 0 : value > 1 ? 1 : value;
}

/* A 2r x 2r circle (or ring) whose quarters are the four corners; coverage from each pixel centre's distance to the arc. */
static pixman_image_t *corner_mask_build(int radius, int stroke) {
    int size = 2 * radius;
    pixman_image_t *mask = pixman_image_create_bits(PIXMAN_a8, size, size, NULL, 0);
    if (!mask) return NULL;
    uint8_t *pixels = (uint8_t *)pixman_image_get_data(mask);
    int stride = pixman_image_get_stride(mask);
    for (int row = 0; row < size; row++)
        for (int column = 0; column < size; column++) {
            float distance = hypotf((float)column + 0.5f - (float)radius, (float)row + 0.5f - (float)radius);
            float outer = clamped_coverage((float)radius - distance + 0.5f);
            float inner = stroke ? clamped_coverage((float)(radius - stroke) - distance + 0.5f) : 0;
            pixels[row * stride + column] = (uint8_t)lroundf((outer - inner) * (float)CHANNEL_MAXIMUM);
        }
    return mask;
}

static pixman_image_t *corner_mask(toolkit_window_t *window, int radius, int stroke) {
    toolkit_corner_mask_t *slot = &window->corner_masks[((unsigned)radius * CORNER_HASH_PRIME + (unsigned)stroke) % TOOLKIT_CORNER_CACHE_SIZE];
    if (slot->mask && slot->radius == radius && slot->stroke == stroke) return slot->mask;
    if (slot->mask) pixman_image_unref(slot->mask);
    *slot = (toolkit_corner_mask_t){ radius, stroke, corner_mask_build(radius, stroke) };
    return slot->mask;
}

static void rounded_corners(toolkit_canvas_t *canvas, const rounded_shape_t *shape) {
    int radius = shape->radius;
    const device_box_t *box = &shape->box;
    pixman_image_t *mask = corner_mask(canvas->window, radius, shape->stroke);
    if (!mask) return;
    paint(canvas, &(piece_t){ shape->source, mask, 0, 0, { box->x0, box->y0, box->x0 + radius, box->y0 + radius } });
    paint(canvas, &(piece_t){ shape->source, mask, radius, 0, { box->x1 - radius, box->y0, box->x1, box->y0 + radius } });
    paint(canvas, &(piece_t){ shape->source, mask, 0, radius, { box->x0, box->y1 - radius, box->x0 + radius, box->y1 } });
    paint(canvas, &(piece_t){ shape->source, mask, radius, radius, { box->x1 - radius, box->y1 - radius, box->x1, box->y1 } });
}

/* A straight edge, cut into dashes along its longer side when the shape is dashed. */
static void edge_paint(toolkit_canvas_t *canvas, const rounded_shape_t *shape, const device_box_t *edge) {
    int dash = shape->dash, horizontal = edge->x1 - edge->x0 > edge->y1 - edge->y0;
    if (dash <= 0) { paint(canvas, &(piece_t){ shape->source, NULL, 0, 0, *edge }); return; }
    int start = horizontal ? edge->x0 : edge->y0, end = horizontal ? edge->x1 : edge->y1;
    for (int position = start; position < end; position += 2 * dash) {
        int stop = position + dash < end ? position + dash : end;
        device_box_t piece = horizontal ? (device_box_t){ position, edge->y0, stop, edge->y1 } : (device_box_t){ edge->x0, position, edge->x1, stop };
        paint(canvas, &(piece_t){ shape->source, NULL, 0, 0, piece });
    }
}

static void rounded_paint(toolkit_canvas_t *canvas, const rounded_shape_t *shape) {
    const device_box_t *box = &shape->box;
    int radius = shape->radius, stroke = shape->stroke;
    if (radius > 0) rounded_corners(canvas, shape);
    if (stroke == 0) {
        paint(canvas, &(piece_t){ shape->source, NULL, 0, 0, { box->x0 + radius, box->y0, box->x1 - radius, box->y0 + radius } });
        paint(canvas, &(piece_t){ shape->source, NULL, 0, 0, { box->x0, box->y0 + radius, box->x1, box->y1 - radius } });
        paint(canvas, &(piece_t){ shape->source, NULL, 0, 0, { box->x0 + radius, box->y1 - radius, box->x1 - radius, box->y1 } });
        return;
    }
    int edge = radius > stroke ? radius : stroke;
    edge_paint(canvas, shape, &(device_box_t){ box->x0 + radius, box->y0, box->x1 - radius, box->y0 + stroke });
    edge_paint(canvas, shape, &(device_box_t){ box->x0 + radius, box->y1 - stroke, box->x1 - radius, box->y1 });
    edge_paint(canvas, shape, &(device_box_t){ box->x0, box->y0 + edge, box->x0 + stroke, box->y1 - edge });
    edge_paint(canvas, shape, &(device_box_t){ box->x1 - stroke, box->y0 + edge, box->x1, box->y1 - edge });
}

static pixman_image_t *solid_source(toolkit_color_t color) {
    pixman_color_t pixman_color = toolkit_pixman_color(color);
    return pixman_image_create_solid_fill(&pixman_color);
}

static pixman_image_t *radial_source(const toolkit_canvas_t *canvas, const toolkit_gradient_t *gradient, const pixman_gradient_stop_t *stops) {
    float scale = canvas->scale, width = gradient->area.width * scale, height = gradient->area.height * scale;
    double centre_x = (gradient->area.x * scale) + gradient->start_x * width, centre_y = (gradient->area.y * scale) + gradient->start_y * height;
    double radius_x = gradient->radius_x * width, radius_y = gradient->radius_y * height;
    if (radius_x <= 0 || radius_y <= 0) return NULL;
    pixman_point_fixed_t centre = { pixman_double_to_fixed(centre_x), pixman_double_to_fixed(centre_y) };
    pixman_image_t *source = pixman_image_create_radial_gradient(&centre, &centre, 0, pixman_double_to_fixed(radius_x), stops, gradient->stop_count);
    if (!source) return NULL;
    double squeeze = radius_x / radius_y;   /* turns the circle into the ellipse */
    pixman_transform_t transform;
    pixman_transform_init_identity(&transform);
    transform.matrix[1][1] = pixman_double_to_fixed(squeeze);
    transform.matrix[1][2] = pixman_double_to_fixed(centre_y * (1 - squeeze));
    pixman_image_set_transform(source, &transform);
    return source;
}

static pixman_image_t *gradient_source(const toolkit_canvas_t *canvas, const toolkit_gradient_t *gradient) {
    pixman_gradient_stop_t stops[GRADIENT_STOP_LIMIT];
    if (gradient->stop_count < 1 || gradient->stop_count > GRADIENT_STOP_LIMIT) return NULL;
    for (int index = 0; index < gradient->stop_count; index++)
        stops[index] = (pixman_gradient_stop_t){ pixman_double_to_fixed(gradient->stops[index].offset), straight_color(gradient->stops[index].color) };
    pixman_image_t *source;
    if (gradient->radial) source = radial_source(canvas, gradient, stops);
    else {
        float scale = canvas->scale, width = gradient->area.width * scale, height = gradient->area.height * scale;
        float left = gradient->area.x * scale, top = gradient->area.y * scale;
        pixman_point_fixed_t start = { pixman_double_to_fixed(left + gradient->start_x * width), pixman_double_to_fixed(top + gradient->start_y * height) };
        pixman_point_fixed_t end = { pixman_double_to_fixed(left + gradient->end_x * width), pixman_double_to_fixed(top + gradient->end_y * height) };
        source = pixman_image_create_linear_gradient(&start, &end, stops, gradient->stop_count);
    }
    if (source) pixman_image_set_repeat(source, PIXMAN_REPEAT_PAD);
    return source;
}

static int device_radius(const toolkit_canvas_t *canvas, float radius, const device_box_t *box) {
    int result = (int)lroundf(radius * canvas->scale);
    int limit = (box->x1 - box->x0 < box->y1 - box->y0 ? box->x1 - box->x0 : box->y1 - box->y0) / 2;
    return result < 0 ? 0 : result > limit ? limit : result;
}

static pixman_image_t *fill_source(const toolkit_canvas_t *canvas, const toolkit_box_t *box) {
    if (box->fill_gradient) return canvas->window->high_contrast ? NULL : gradient_source(canvas, box->fill_gradient);
    toolkit_color_t color = fill_color(canvas, box->fill);
    return (color >> 24) ? solid_source(color) : NULL;
}

static void box_paint(toolkit_canvas_t *canvas, const toolkit_box_t *box, int dashed) {
    device_box_t area = device_box(canvas, &box->area);
    int radius = device_radius(canvas, box->radius, &area);
    pixman_image_t *fill = fill_source(canvas, box);
    if (fill) {
        rounded_paint(canvas, &(rounded_shape_t){ fill, area, radius, 0, 0 });
        pixman_image_unref(fill);
    }
    if (!(box->stroke >> 24)) return;
    pixman_image_t *stroke = solid_source(stroke_color(canvas, box->stroke));
    if (!stroke) return;
    float width = canvas->window->high_contrast && box->stroke_width < CONTRAST_STROKE_MINIMUM ? CONTRAST_STROKE_MINIMUM : box->stroke_width;
    int stroke_width = (int)lroundf(width * canvas->scale);
    int dash = dashed ? (int)lroundf(DASH_LENGTH * canvas->scale) : 0;
    rounded_paint(canvas, &(rounded_shape_t){ stroke, area, radius, stroke_width > 0 ? stroke_width : 1, dash });
    pixman_image_unref(stroke);
}

void toolkit_draw_box(toolkit_canvas_t *canvas, const toolkit_box_t *box) {
    box_paint(canvas, box, 0);
}

void toolkit_draw_dashed_box(toolkit_canvas_t *canvas, const toolkit_box_t *box) {
    box_paint(canvas, box, 1);
}

void toolkit_draw_gradient(toolkit_canvas_t *canvas, const toolkit_gradient_t *gradient) {
    if (canvas->window->high_contrast) return;   /* glows and tints only lower the contrast */
    pixman_image_t *source = gradient_source(canvas, gradient);
    if (!source) return;
    paint(canvas, &(piece_t){ source, NULL, 0, 0, device_box(canvas, &gradient->area) });
    pixman_image_unref(source);
}

/* Fluent colour icons (names ending in "_color") are never tinted; every other icon is a glyph drawn in one colour. */
static int icon_has_colors(const char *name) {
    static const char suffix[] = "_color";
    size_t length = strlen(name);
    return length >= sizeof(suffix) - 1 && memcmp(name + length - (sizeof(suffix) - 1), suffix, sizeof(suffix) - 1) == 0;
}

void toolkit_draw_icon(toolkit_canvas_t *canvas, const toolkit_icon_t *icon) {
    if (!canvas->window->icons) return;
    device_box_t area = device_box(canvas, &icon->area);
    uint32_t color = icon_has_colors(icon->name) ? ICON_KEEP_COLORS : toolkit_text_color(canvas, icon->color);
    icon_request_t request = { icon->name, area.x1 - area.x0, color };
    pixman_image_t *image = icon_library_image(canvas->window->icons, &request);
    if (!image) return;
    pixman_image_composite32(PIXMAN_OP_OVER, image, NULL, canvas->image, 0, 0, 0, 0, area.x0, area.y0, request.size, request.size);
}

/* CSS: the gradient line runs through the centre, long enough that the corners get the end colours. */
void toolkit_gradient_set_angle(toolkit_gradient_t *gradient, float degrees) {
    float angle = degrees * (float)M_PI / DEGREES_PER_HALF_TURN, direction_x = sinf(angle), direction_y = -cosf(angle);
    float width = gradient->area.width, height = gradient->area.height;
    if (width <= 0 || height <= 0) return;
    float half_length = (fabsf(width * direction_x) + fabsf(height * direction_y)) / 2;
    float half_x = half_length * direction_x / width, half_y = half_length * direction_y / height;
    gradient->start_x = 0.5f - half_x;
    gradient->start_y = 0.5f - half_y;
    gradient->end_x = 0.5f + half_x;
    gradient->end_y = 0.5f + half_y;
}

static void wallpaper_render(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area) {
    toolkit_gradient_t base = { .area = *area, .stops = wallpaper_base, .stop_count = sizeof(wallpaper_base) / sizeof(wallpaper_base[0]) };
    toolkit_gradient_set_angle(&base, WALLPAPER_ANGLE);
    toolkit_draw_gradient(canvas, &base);
    for (size_t index = 0; index < sizeof(wallpaper_glows) / sizeof(wallpaper_glows[0]); index++) {
        const wallpaper_glow_t *glow = &wallpaper_glows[index];
        toolkit_draw_gradient(canvas, &(toolkit_gradient_t){ *area, 1, glow->x, glow->y, 0, 0, glow->radius_x, glow->radius_y,
                                                             glow->stops, WALLPAPER_GLOW_STOPS });
    }
}

/* The cached rendering of this size, moved to the front; the oldest one is replaced on a miss (two sizes: a short scan). */
static pixman_image_t *wallpaper_cached(toolkit_canvas_t *canvas, int width, int height) {
    pixman_image_t **cache = canvas->window->wallpapers;
    int slot = 0;
    while (slot < TOOLKIT_WALLPAPER_CACHE - 1 && !(cache[slot] && pixman_image_get_width(cache[slot]) == width && pixman_image_get_height(cache[slot]) == height))
        slot++;
    pixman_image_t *image = cache[slot];
    int hit = image && pixman_image_get_width(image) == width && pixman_image_get_height(image) == height;
    for (; slot > 0; slot--) cache[slot] = cache[slot - 1];
    if (hit) return cache[0] = image;
    if (image) pixman_image_unref(image);
    image = cache[0] = pixman_image_create_bits(PIXMAN_x8r8g8b8, width, height, NULL, 0);
    if (!image) return NULL;
    toolkit_canvas_t target = { .image = image, .scale = canvas->scale, .width = (float)width / canvas->scale,
                                .height = (float)height / canvas->scale, .window = canvas->window };
    wallpaper_render(&target, &(toolkit_rectangle_t){ 0, 0, target.width, target.height });
    return image;
}

/* Four full-size gradients are slow, so the wallpaper is rendered once per size and copied after that; black in high contrast. */
void toolkit_draw_wallpaper(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area) {
    device_box_t box = device_box(canvas, area);
    int width = box.x1 - box.x0, height = box.y1 - box.y0;
    if (width <= 0 || height <= 0) return;
    if (canvas->window->high_contrast) {
        pixman_image_t *black = solid_source(CONTRAST_BACKGROUND);
        if (black) paint(canvas, &(piece_t){ black, NULL, 0, 0, box });
        if (black) pixman_image_unref(black);
        return;
    }
    pixman_image_t *image = wallpaper_cached(canvas, width, height);
    if (image) pixman_image_composite32(PIXMAN_OP_SRC, image, NULL, canvas->image, 0, 0, 0, 0, box.x0, box.y0, width, height);
}

/* ── Graphs ────────────────────────────────────────────────────────────── */

static pixman_point_fixed_t fixed_point(double x, double y) {
    return (pixman_point_fixed_t){ pixman_double_to_fixed(x), pixman_double_to_fixed(y) };
}

static void triangles_paint(toolkit_canvas_t *canvas, const pixman_triangle_t *triangles, int count, toolkit_color_t color) {
    if (count == 0 || !(color >> 24)) return;
    pixman_image_t *source = solid_source(color);
    if (!source) return;
    pixman_composite_triangles(PIXMAN_OP_OVER, source, canvas->image, PIXMAN_a8, 0, 0, 0, 0, count, triangles);
    pixman_image_unref(source);
}

void toolkit_draw_graph(toolkit_canvas_t *canvas, const toolkit_graph_t *graph) {
    int count = graph->count < TOOLKIT_GRAPH_LIMIT ? graph->count : TOOLKIT_GRAPH_LIMIT;
    if (count < 2 || graph->slots < 2) return;
    float scale = canvas->scale, left = graph->area.x * scale, right = (graph->area.x + graph->area.width) * scale;
    float top = graph->area.y * scale, bottom = (graph->area.y + graph->area.height) * scale, step = (right - left) / (float)(graph->slots - 1);
    double x[TOOLKIT_GRAPH_LIMIT], y[TOOLKIT_GRAPH_LIMIT];
    for (int index = 0; index < count; index++) {
        float value = graph->values[index] < 0 ? 0 : graph->values[index] > 100 ? 100 : graph->values[index];
        x[index] = right - (float)(count - 1 - index) * step;
        y[index] = bottom - (bottom - top) * value / 100;
    }
    static pixman_triangle_t fill[2 * TOOLKIT_GRAPH_LIMIT], line[2 * TOOLKIT_GRAPH_LIMIT];
    int fills = 0, lines = 0;
    double half = GRAPH_LINE_WIDTH * scale / 2;
    for (int index = 0; index + 1 < count; index++) {
        if (x[index + 1] <= left) continue;
        fill[fills++] = (pixman_triangle_t){ fixed_point(x[index], bottom), fixed_point(x[index], y[index]), fixed_point(x[index + 1], y[index + 1]) };
        fill[fills++] = (pixman_triangle_t){ fixed_point(x[index], bottom), fixed_point(x[index + 1], y[index + 1]), fixed_point(x[index + 1], bottom) };
        double run = x[index + 1] - x[index], rise = y[index + 1] - y[index], length = sqrt(run * run + rise * rise);
        double normal_x = length > 0 ? -rise / length * half : 0, normal_y = length > 0 ? run / length * half : half;
        pixman_point_fixed_t corners[4] = { fixed_point(x[index] + normal_x, y[index] + normal_y), fixed_point(x[index] - normal_x, y[index] - normal_y),
                                            fixed_point(x[index + 1] - normal_x, y[index + 1] - normal_y), fixed_point(x[index + 1] + normal_x, y[index + 1] + normal_y) };
        line[lines++] = (pixman_triangle_t){ corners[0], corners[1], corners[2] };
        line[lines++] = (pixman_triangle_t){ corners[0], corners[2], corners[3] };
    }
    toolkit_clip_t saved = toolkit_clip_narrow(canvas, &graph->area);
    triangles_paint(canvas, fill, fills, fill_color(canvas, (graph->color & RGB_MASK) | (GRAPH_FILL_ALPHA << 24)));
    triangles_paint(canvas, line, lines, stroke_color(canvas, graph->color));
    toolkit_clip_restore(canvas, &saved);
}
