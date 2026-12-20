/* distribution/desktop/toolkit/text.c — Inter text: HarfBuzz shapes, FreeType rasterizes into a pixman glyph cache, greedy wrap at spaces. */
#include "toolkit_private.h"
#include <fcntl.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H
#include <hb.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define FIXED_26_6_ONE       64
#define DPI                  72        /* one point per pixel, so char sizes are pixel sizes */
#define AXIS_LIMIT           4
#define NO_AXIS              (-1)
#define FONT_KEY_SIZE_SHIFT  16
#define VARIATION_COUNT      2

struct toolkit_text_engine {
    uint8_t              *font_data;
    size_t                font_size;
    FT_Library            library;
    FT_Face               face;
    hb_font_t            *font;
    hb_buffer_t          *buffer;
    pixman_glyph_cache_t *glyph_cache;
    pixman_glyph_t       *glyphs;
    int                   glyph_capacity;
    FT_Fixed              coordinates[AXIS_LIMIT];   /* FreeType design coordinates, 16.16 */
    unsigned              axis_count;
    int                   weight_axis, size_axis;
    FT_F26Dot6            raster_size;               /* what the FreeType face is set to now */
    int                   raster_weight, raster_optical_size;
};

typedef struct {
    int size;               /* device pixels, 26.6 */
    int weight;
    int optical_size;       /* logical pixels, Inter's opsz axis like CSS font-optical-sizing */
} text_style_t;

typedef struct {
    const hb_glyph_info_t     *infos;
    const hb_glyph_position_t *positions;
    unsigned                   count;
    const char                *text;
} shaped_t;

typedef struct {
    unsigned      start, end, next;
    hb_position_t width;
} line_t;

typedef struct {
    toolkit_text_engine_t *engine;
    text_style_t           style;
    toolkit_canvas_t      *canvas;   /* NULL while only measuring */
    pixman_image_t        *source;
    int                    left, top;   /* device pixels */
    hb_position_t          maximum, widest, line_height, ascender;
    int                    lines;
} layout_t;

static void engine_close(toolkit_text_engine_t *engine) {
    if (engine->glyph_cache) pixman_glyph_cache_destroy(engine->glyph_cache);
    if (engine->buffer) hb_buffer_destroy(engine->buffer);
    if (engine->font) hb_font_destroy(engine->font);
    if (engine->face) FT_Done_Face(engine->face);
    if (engine->library) FT_Done_FreeType(engine->library);
    if (engine->font_data) munmap(engine->font_data, engine->font_size);
    free(engine->glyphs);
    free(engine);
}

static int font_map(toolkit_text_engine_t *engine, const char *path) {
    int descriptor = open(path, O_RDONLY | O_CLOEXEC);
    struct stat status;
    if (descriptor < 0) return -1;
    if (fstat(descriptor, &status) < 0 || status.st_size <= 0) { close(descriptor); return -1; }
    void *data = mmap(NULL, (size_t)status.st_size, PROT_READ, MAP_PRIVATE, descriptor, 0);
    close(descriptor);
    if (data == MAP_FAILED) return -1;
    engine->font_data = data;
    engine->font_size = (size_t)status.st_size;
    return 0;
}

static void axes_find(toolkit_text_engine_t *engine) {
    FT_MM_Var *variation;
    engine->weight_axis = engine->size_axis = NO_AXIS;
    if (FT_Get_MM_Var(engine->face, &variation) != 0) return;
    engine->axis_count = variation->num_axis < AXIS_LIMIT ? variation->num_axis : AXIS_LIMIT;
    for (unsigned axis = 0; axis < engine->axis_count; axis++) {
        engine->coordinates[axis] = variation->axis[axis].def;
        if (variation->axis[axis].tag == FT_MAKE_TAG('w', 'g', 'h', 't')) engine->weight_axis = (int)axis;
        if (variation->axis[axis].tag == FT_MAKE_TAG('o', 'p', 's', 'z')) engine->size_axis = (int)axis;
    }
    FT_Done_MM_Var(engine->library, variation);
}

toolkit_text_engine_t *toolkit_text_engine_open(const char *path) {
    toolkit_text_engine_t *engine = calloc(1, sizeof(*engine));
    if (!engine) return NULL;
    if (font_map(engine, path) < 0 || FT_Init_FreeType(&engine->library) != 0 ||
        FT_New_Memory_Face(engine->library, engine->font_data, (FT_Long)engine->font_size, 0, &engine->face) != 0) {
        engine_close(engine);
        return NULL;
    }
    axes_find(engine);
    hb_blob_t *blob = hb_blob_create((const char *)engine->font_data, (unsigned)engine->font_size, HB_MEMORY_MODE_READONLY, NULL, NULL);
    hb_face_t *face = hb_face_create(blob, 0);
    engine->font = hb_font_create(face);
    hb_face_destroy(face);
    hb_blob_destroy(blob);
    engine->buffer = hb_buffer_create();
    engine->glyph_cache = pixman_glyph_cache_create();
    if (!engine->glyph_cache || !hb_buffer_allocation_successful(engine->buffer)) { engine_close(engine); return NULL; }
    return engine;
}

static text_style_t style_of(const toolkit_canvas_t *canvas, const toolkit_text_t *text) {
    return (text_style_t){ (int)lroundf(text->size * canvas->scale * FIXED_26_6_ONE), (int)text->weight, (int)lroundf(text->size) };
}

static void font_configure(toolkit_text_engine_t *engine, const text_style_t *style) {
    hb_variation_t variations[VARIATION_COUNT] = {
        { HB_TAG('w', 'g', 'h', 't'), (float)style->weight },
        { HB_TAG('o', 'p', 's', 'z'), (float)style->optical_size },
    };
    hb_font_set_variations(engine->font, variations, VARIATION_COUNT);
    hb_font_set_scale(engine->font, style->size, style->size);
}

static void shape(toolkit_text_engine_t *engine, const text_style_t *style, const char *text, int length) {
    font_configure(engine, style);
    hb_buffer_clear_contents(engine->buffer);
    hb_buffer_add_utf8(engine->buffer, text, length, 0, length);
    hb_buffer_guess_segment_properties(engine->buffer);
    hb_shape(engine->font, engine->buffer, NULL, 0);
}

/* Greedy line breaking: the line ends at the last space that fits; a word wider than the line breaks anywhere. */
static line_t line_next(const shaped_t *shaped, unsigned start, hb_position_t maximum) {
    hb_position_t width = 0, width_at_break = 0;
    unsigned break_at = start;
    for (unsigned index = start; index < shaped->count; index++) {
        hb_position_t advance = shaped->positions[index].x_advance;
        if (shaped->text[shaped->infos[index].cluster] == ' ') { break_at = index; width_at_break = width; }
        if (maximum > 0 && width + advance > maximum && index > start) {
            if (break_at > start) return (line_t){ start, break_at, break_at + 1, width_at_break };
            return (line_t){ start, index, index, width };
        }
        width += advance;
    }
    return (line_t){ start, shaped->count, shaped->count, width };
}

static void face_configure(toolkit_text_engine_t *engine, const text_style_t *style) {
    if (engine->raster_weight != style->weight || engine->raster_optical_size != style->optical_size) {
        if (engine->weight_axis != NO_AXIS) engine->coordinates[engine->weight_axis] = (FT_Fixed)style->weight << 16;
        if (engine->size_axis != NO_AXIS) engine->coordinates[engine->size_axis] = (FT_Fixed)style->optical_size << 16;
        if (engine->axis_count) FT_Set_Var_Design_Coordinates(engine->face, engine->axis_count, engine->coordinates);
        engine->raster_weight = style->weight;
        engine->raster_optical_size = style->optical_size;
    }
    if (engine->raster_size != style->size) {
        FT_Set_Char_Size(engine->face, 0, style->size, DPI, DPI);
        engine->raster_size = style->size;
    }
}

static const void *glyph_rasterize(toolkit_text_engine_t *engine, const text_style_t *style, void *font_key, uint32_t glyph_id) {
    face_configure(engine, style);
    if (FT_Load_Glyph(engine->face, glyph_id, FT_LOAD_TARGET_LIGHT | FT_LOAD_RENDER) != 0) return NULL;
    FT_GlyphSlot slot = engine->face->glyph;
    const FT_Bitmap *bitmap = &slot->bitmap;
    if (bitmap->pixel_mode != FT_PIXEL_MODE_GRAY) return NULL;
    int width = bitmap->width ? (int)bitmap->width : 1, height = bitmap->rows ? (int)bitmap->rows : 1;
    pixman_image_t *image = pixman_image_create_bits(PIXMAN_a8, width, height, NULL, 0);
    if (!image) return NULL;
    uint8_t *pixels = (uint8_t *)pixman_image_get_data(image);
    int stride = pixman_image_get_stride(image);
    for (unsigned row = 0; row < bitmap->rows; row++)
        memcpy(pixels + row * (unsigned)stride, bitmap->buffer + (long)row * bitmap->pitch, bitmap->width);
    const void *glyph = pixman_glyph_cache_insert(engine->glyph_cache, font_key, (void *)(uintptr_t)(glyph_id + 1),
                                                  -slot->bitmap_left, slot->bitmap_top, image);
    pixman_image_unref(image);
    return glyph;
}

static const void *glyph_find(toolkit_text_engine_t *engine, const text_style_t *style, uint32_t glyph_id) {
    void *font_key = (void *)(((uintptr_t)style->size << FONT_KEY_SIZE_SHIFT) | (uintptr_t)style->weight);
    const void *glyph = pixman_glyph_cache_lookup(engine->glyph_cache, font_key, (void *)(uintptr_t)(glyph_id + 1));
    return glyph ? glyph : glyph_rasterize(engine, style, font_key, glyph_id);
}

static int glyphs_reserve(toolkit_text_engine_t *engine, unsigned count) {
    if ((int)count <= engine->glyph_capacity) return 0;
    pixman_glyph_t *glyphs = realloc(engine->glyphs, count * sizeof(*glyphs));
    if (!glyphs) return -1;
    engine->glyphs = glyphs;
    engine->glyph_capacity = (int)count;
    return 0;
}

static void line_draw(layout_t *layout, const shaped_t *shaped, const line_t *line) {
    toolkit_text_engine_t *engine = layout->engine;
    if (glyphs_reserve(engine, line->end - line->start) < 0) return;
    hb_position_t pen = 0, baseline = layout->top * FIXED_26_6_ONE + layout->lines * layout->line_height + layout->ascender;
    int count = 0;
    for (unsigned index = line->start; index < line->end; index++) {
        const hb_glyph_position_t *position = &shaped->positions[index];
        const void *glyph = glyph_find(engine, &layout->style, shaped->infos[index].codepoint);
        if (glyph) engine->glyphs[count++] = (pixman_glyph_t){
            layout->left + (pen + position->x_offset + FIXED_26_6_ONE / 2) / FIXED_26_6_ONE,
            (baseline - position->y_offset + FIXED_26_6_ONE / 2) / FIXED_26_6_ONE, glyph };
        pen += position->x_advance;
    }
    pixman_composite_glyphs_no_mask(PIXMAN_OP_OVER, layout->source, layout->canvas->image, 0, 0, 0, 0, engine->glyph_cache, count, engine->glyphs);
}

static void paragraph_layout(layout_t *layout, const char *text, int length) {
    shape(layout->engine, &layout->style, text, length);
    unsigned count;
    shaped_t shaped = { hb_buffer_get_glyph_infos(layout->engine->buffer, &count), hb_buffer_get_glyph_positions(layout->engine->buffer, NULL), 0, text };
    shaped.count = count;
    unsigned start = 0;
    do {
        line_t line = line_next(&shaped, start, layout->maximum);
        if (line.width > layout->widest) layout->widest = line.width;
        if (layout->canvas) line_draw(layout, &shaped, &line);
        layout->lines++;
        start = line.next;
    } while (start < shaped.count);
}

/* Splits at newlines, then wraps each paragraph; the layout gathers the line count and widest line. */
static void text_layout(layout_t *layout, const toolkit_text_t *text) {
    hb_font_extents_t extents;
    font_configure(layout->engine, &layout->style);
    hb_font_get_h_extents(layout->engine->font, &extents);
    layout->ascender = extents.ascender;
    layout->line_height = extents.ascender - extents.descender + extents.line_gap;
    for (const char *paragraph = text->text;;) {
        const char *end = strchr(paragraph, '\n');
        int length = end ? (int)(end - paragraph) : (int)strlen(paragraph);
        paragraph_layout(layout, paragraph, length);
        if (!end) return;
        paragraph = end + 1;
    }
}

static layout_t layout_of(toolkit_canvas_t *canvas, const toolkit_text_t *text) {
    return (layout_t){
        .engine = canvas->window->text, .style = style_of(canvas, text),
        .left = (int)lroundf(text->x * canvas->scale), .top = (int)lroundf(text->y * canvas->scale),
        .maximum = (hb_position_t)lroundf(text->maximum_width * canvas->scale * FIXED_26_6_ONE),
    };
}

float toolkit_draw_text(toolkit_canvas_t *canvas, const toolkit_text_t *text) {
    if (!canvas->window->text || !text->text) return 0;
    layout_t layout = layout_of(canvas, text);
    pixman_color_t color = toolkit_pixman_color(toolkit_text_color(canvas, text->color));
    layout.source = pixman_image_create_solid_fill(&color);
    if (!layout.source) return 0;
    layout.canvas = canvas;
    pixman_glyph_cache_freeze(layout.engine->glyph_cache);
    text_layout(&layout, text);
    pixman_glyph_cache_thaw(layout.engine->glyph_cache);
    pixman_image_unref(layout.source);
    return (float)(layout.lines * layout.line_height) / (canvas->scale * FIXED_26_6_ONE);
}

float toolkit_text_width(toolkit_canvas_t *canvas, const toolkit_text_t *text) {
    if (!canvas->window->text || !text->text) return 0;
    layout_t layout = layout_of(canvas, text);
    text_layout(&layout, text);
    return (float)layout.widest / (canvas->scale * FIXED_26_6_ONE);
}

#define ELLIPSIS          "\xE2\x80\xA6"
#define FITTED_CAPACITY   512
#define UTF8_CONTINUATION_MASK 0xC0
#define UTF8_CONTINUATION      0x80

static size_t character_boundary(const char *text, size_t position) {
    while (position > 0 && ((unsigned char)text[position] & UTF8_CONTINUATION_MASK) == UTF8_CONTINUATION) position--;
    return position;
}

static int prefix_fits(toolkit_canvas_t *canvas, const toolkit_text_t *piece, const char *text, size_t length) {
    char *buffer = (char *)piece->text;
    memcpy(buffer, text, length);
    memcpy(buffer + length, ELLIPSIS, sizeof(ELLIPSIS));
    toolkit_text_t line = *piece;
    line.maximum_width = 0;
    return toolkit_text_width(canvas, &line) <= piece->maximum_width;
}

/* The longest prefix, cut at a character boundary, that fits with the ellipsis: a binary search over its length. */
static size_t fitting_prefix(toolkit_canvas_t *canvas, const toolkit_text_t *piece, const char *text, size_t length) {
    size_t low = 0, high = length;
    while (low < high) {
        size_t middle = low + (high - low + 1) / 2;
        if (prefix_fits(canvas, piece, text, character_boundary(text, middle))) low = middle;
        else high = middle - 1;
    }
    return character_boundary(text, low);
}

float toolkit_draw_text_fitted(toolkit_canvas_t *canvas, const toolkit_text_t *text) {
    if (!text->text) return 0;
    toolkit_text_t whole = *text;
    whole.maximum_width = 0;
    if (text->maximum_width <= 0 || toolkit_text_width(canvas, &whole) <= text->maximum_width) return toolkit_draw_text(canvas, &whole);
    char buffer[FITTED_CAPACITY];
    size_t length = strlen(text->text);
    if (length + sizeof(ELLIPSIS) > sizeof(buffer)) length = sizeof(buffer) - sizeof(ELLIPSIS);
    toolkit_text_t piece = *text;
    piece.text = buffer;
    size_t kept = fitting_prefix(canvas, &piece, text->text, length);
    memcpy(buffer, text->text, kept);
    memcpy(buffer + kept, ELLIPSIS, sizeof(ELLIPSIS));
    piece.maximum_width = 0;
    return toolkit_draw_text(canvas, &piece);
}

float toolkit_text_line_height(toolkit_canvas_t *canvas, float size) {
    if (!canvas->window->text) return size;
    toolkit_text_t text = { "", 0, 0, size, TOOLKIT_WEIGHT_REGULAR, 0, 0 };
    layout_t layout = layout_of(canvas, &text);
    text_layout(&layout, &text);
    return (float)layout.line_height / (canvas->scale * FIXED_26_6_ONE);
}

float toolkit_text_height(toolkit_canvas_t *canvas, const toolkit_text_t *text) {
    if (!canvas->window->text || !text->text) return 0;
    layout_t layout = layout_of(canvas, text);
    text_layout(&layout, text);
    return (float)(layout.lines * layout.line_height) / (canvas->scale * FIXED_26_6_ONE);
}
