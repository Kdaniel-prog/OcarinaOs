/* distribution/desktop/toolkit/image.c — premultiplied ARGB images: made at build time (tools/make_logo_image.py) or read from PNG and JPEG photos, scaled by pixman. */
#include "toolkit_private.h"
#include <fcntl.h>
#include <jpeglib.h>
#include <math.h>
#include <png.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define IMAGE_MAGIC         "OCIM"
#define IMAGE_MAGIC_LENGTH  4
#define IMAGE_SIZE_LIMIT    4096
#define PHOTO_SIZE_LIMIT    16384   /* a JPEG is decoded at 1/2, 1/4 or 1/8 size, so large photos fit under IMAGE_SIZE_LIMIT */
#define SUBSAMPLE_BITS      4
#define SIGNATURE_LENGTH    3
#define JPEG_SCALE_LIMIT    8
#define CHANNEL_MAXIMUM     255u
#define ALPHA_SHIFT         24

typedef struct {
    char     magic[IMAGE_MAGIC_LENGTH];
    uint32_t width, height;
} image_header_t;

static const unsigned char png_signature[SIGNATURE_LENGTH] = { 0x89, 'P', 'N' };
static const unsigned char jpeg_signature[SIGNATURE_LENGTH] = { 0xFF, 0xD8, 0xFF };

toolkit_image_t *toolkit_image_open(const char *path) {
    int descriptor = open(path, O_RDONLY | O_CLOEXEC);
    struct stat status;
    if (descriptor < 0) return NULL;
    void *mapping = fstat(descriptor, &status) == 0 && (size_t)status.st_size >= sizeof(image_header_t)
                  ? mmap(NULL, (size_t)status.st_size, PROT_READ, MAP_PRIVATE, descriptor, 0) : MAP_FAILED;
    close(descriptor);
    if (mapping == MAP_FAILED) return NULL;
    const image_header_t *header = mapping;
    size_t size = (size_t)status.st_size;
    toolkit_image_t *image = NULL;
    if (memcmp(header->magic, IMAGE_MAGIC, IMAGE_MAGIC_LENGTH) == 0 && header->width && header->height &&
        header->width <= IMAGE_SIZE_LIMIT && header->height <= IMAGE_SIZE_LIMIT &&
        size == sizeof(*header) + (size_t)header->width * header->height * sizeof(uint32_t) && (image = calloc(1, sizeof(*image)))) {
        *image = (toolkit_image_t){ mapping, size, NULL, pixman_image_create_bits(PIXMAN_a8r8g8b8, (int)header->width, (int)header->height,
                                                                                  (uint32_t *)(header + 1), (int)(header->width * sizeof(uint32_t))), NULL };
        if (image->pixels) return image;
        free(image);
    }
    munmap(mapping, size);
    return NULL;
}

toolkit_image_t *toolkit_image_create(const toolkit_canvas_t *canvas, float width, float height) {
    int device_width = (int)lroundf(width * canvas->scale), device_height = (int)lroundf(height * canvas->scale);
    toolkit_image_t *image = device_width > 0 && device_height > 0 && device_width <= IMAGE_SIZE_LIMIT && device_height <= IMAGE_SIZE_LIMIT
                           ? calloc(1, sizeof(*image)) : NULL;
    if (!image) return NULL;
    image->pixels = pixman_image_create_bits(PIXMAN_a8r8g8b8, device_width, device_height, NULL, device_width * (int)sizeof(uint32_t));
    if (image->pixels) return image;
    free(image);
    return NULL;
}

void toolkit_image_close(toolkit_image_t *image) {
    if (!image) return;
    if (image->pixels) pixman_image_unref(image->pixels);
    if (image->circle) pixman_image_unref(image->circle);
    if (image->mapping) munmap(image->mapping, image->size);
    free(image->memory);
    free(image);
}

/* Downscaling uses a separable convolution so small copies stay smooth; upscaling is bilinear. */
static void image_filter(pixman_image_t *pixels, double scale_x, double scale_y) {
    if (scale_x >= 1 && scale_y >= 1) { pixman_image_set_filter(pixels, PIXMAN_FILTER_BILINEAR, NULL, 0); return; }
    int count = 0;
    pixman_fixed_t *parameters = pixman_filter_create_separable_convolution(&count,
        pixman_double_to_fixed(1 / scale_x), pixman_double_to_fixed(1 / scale_y), PIXMAN_KERNEL_LINEAR, PIXMAN_KERNEL_LINEAR,
        PIXMAN_KERNEL_BOX, PIXMAN_KERNEL_BOX, SUBSAMPLE_BITS, SUBSAMPLE_BITS);
    if (!parameters) { pixman_image_set_filter(pixels, PIXMAN_FILTER_BILINEAR, NULL, 0); return; }
    pixman_image_set_filter(pixels, PIXMAN_FILTER_SEPARABLE_CONVOLUTION, parameters, count);
    free(parameters);
}

typedef struct {
    int left, top, width, height;     /* device pixels */
} device_area_t;

static device_area_t device_area(const toolkit_canvas_t *canvas, const toolkit_rectangle_t *area) {
    return (device_area_t){ (int)lroundf(area->x * canvas->scale), (int)lroundf(area->y * canvas->scale),
                            (int)lroundf(area->width * canvas->scale), (int)lroundf(area->height * canvas->scale) };
}

/* Maps the destination area onto the whole image. */
static void image_fit(const toolkit_image_t *image, const device_area_t *target) {
    double scale_x = (double)target->width / pixman_image_get_width(image->pixels), scale_y = (double)target->height / pixman_image_get_height(image->pixels);
    pixman_transform_t transform;
    pixman_transform_init_scale(&transform, pixman_double_to_fixed(1 / scale_x), pixman_double_to_fixed(1 / scale_y));
    pixman_image_set_transform(image->pixels, &transform);
    image_filter(image->pixels, scale_x, scale_y);
}

void toolkit_draw_image(toolkit_canvas_t *canvas, const toolkit_image_t *image, const toolkit_rectangle_t *area) {
    if (!image) return;
    device_area_t target = device_area(canvas, area);
    if (target.width <= 0 || target.height <= 0) return;
    image_fit(image, &target);
    pixman_image_composite32(PIXMAN_OP_OVER, image->pixels, NULL, canvas->image, 0, 0, 0, 0, target.left, target.top, target.width, target.height);
}

/* An anti-aliased disc filling a size x size square. */
static pixman_image_t *circle_mask_build(int size) {
    pixman_image_t *mask = pixman_image_create_bits(PIXMAN_a8, size, size, NULL, 0);
    if (!mask) return NULL;
    uint8_t *pixels = (uint8_t *)pixman_image_get_data(mask);
    int stride = pixman_image_get_stride(mask);
    float radius = (float)size / 2;
    for (int row = 0; row < size; row++)
        for (int column = 0; column < size; column++) {
            float coverage = radius - hypotf((float)column + 0.5f - radius, (float)row + 0.5f - radius) + 0.5f;
            pixels[row * stride + column] = (uint8_t)lroundf((coverage < 0 ? 0 : coverage > 1 ? 1 : coverage) * (float)CHANNEL_MAXIMUM);
        }
    return mask;
}

void toolkit_draw_image_round(toolkit_canvas_t *canvas, const toolkit_image_t *image, const toolkit_rectangle_t *area) {
    if (!image) return;
    device_area_t target = device_area(canvas, area);
    if (target.width <= 0 || target.width != target.height) return;
    toolkit_image_t *cached = (toolkit_image_t *)image;   /* the mask is a cache, not part of the picture */
    if (!cached->circle || pixman_image_get_width(cached->circle) != target.width) {
        if (cached->circle) pixman_image_unref(cached->circle);
        cached->circle = circle_mask_build(target.width);
        if (!cached->circle) return;
    }
    image_fit(image, &target);
    pixman_image_composite32(PIXMAN_OP_OVER, image->pixels, cached->circle, canvas->image, 0, 0, 0, 0, target.left, target.top, target.width, target.height);
}

/* Photo decoding: straight-alpha BGRA rows (0xAARRGGBB words on x86) into one malloc'd block. */
typedef struct {
    uint32_t *pixels;
    int       width, height;
} photo_t;

static void photo_premultiply(photo_t *photo) {
    size_t count = (size_t)photo->width * (size_t)photo->height;
    for (size_t index = 0; index < count; index++) {
        uint32_t pixel = photo->pixels[index], alpha = pixel >> ALPHA_SHIFT;
        if (alpha == CHANNEL_MAXIMUM) continue;
        uint32_t red = ((pixel >> 16) & 0xFF) * alpha / CHANNEL_MAXIMUM, green = ((pixel >> 8) & 0xFF) * alpha / CHANNEL_MAXIMUM;
        uint32_t blue = (pixel & 0xFF) * alpha / CHANNEL_MAXIMUM;
        photo->pixels[index] = (alpha << ALPHA_SHIFT) | (red << 16) | (green << 8) | blue;
    }
}

static int png_read(const char *path, photo_t *photo) {
    png_image image = { .version = PNG_IMAGE_VERSION };
    if (!png_image_begin_read_from_file(&image, path)) return -1;
    if (image.width == 0 || image.height == 0 || image.width > IMAGE_SIZE_LIMIT || image.height > IMAGE_SIZE_LIMIT) { png_image_free(&image); return -1; }
    image.format = PNG_FORMAT_BGRA;
    photo->pixels = malloc(PNG_IMAGE_SIZE(image));
    if (!photo->pixels || !png_image_finish_read(&image, NULL, photo->pixels, 0, NULL)) { png_image_free(&image); return -1; }
    photo->width = (int)image.width;
    photo->height = (int)image.height;
    photo_premultiply(photo);
    return 0;
}

typedef struct {
    struct jpeg_error_mgr manager;
    jmp_buf               escape;
} jpeg_error_t;

/* libjpeg's default handler calls exit(); this one returns to jpeg_read. */
static void jpeg_error_exit(j_common_ptr decoder) {
    longjmp(((jpeg_error_t *)decoder->err)->escape, 1);
}

/* The smallest 1/n decoding scale that keeps the short side at least size pixels. */
static unsigned jpeg_scale_denominator(const struct jpeg_decompress_struct *decoder, int size) {
    unsigned short_side = decoder->image_width < decoder->image_height ? decoder->image_width : decoder->image_height, denominator = 1;
    while (denominator < JPEG_SCALE_LIMIT && short_side / (denominator * 2) >= (unsigned)size) denominator *= 2;
    return denominator;
}

static int jpeg_rows_read(struct jpeg_decompress_struct *decoder, photo_t *photo) {
    jpeg_start_decompress(decoder);
    photo->width = (int)decoder->output_width;
    photo->height = (int)decoder->output_height;
    if (photo->width > IMAGE_SIZE_LIMIT || photo->height > IMAGE_SIZE_LIMIT) return -1;
    photo->pixels = malloc((size_t)photo->width * (size_t)photo->height * sizeof(uint32_t));
    if (!photo->pixels) return -1;
    while (decoder->output_scanline < decoder->output_height) {
        JSAMPROW row = (JSAMPROW)(photo->pixels + (size_t)decoder->output_scanline * (size_t)photo->width);
        jpeg_read_scanlines(decoder, &row, 1);
    }
    jpeg_finish_decompress(decoder);
    return 0;
}

static int jpeg_read(const char *path, int size, photo_t *photo) {
    FILE *file = fopen(path, "rbe");
    if (!file) return -1;
    struct jpeg_decompress_struct decoder;
    jpeg_error_t error;
    decoder.err = jpeg_std_error(&error.manager);
    error.manager.error_exit = jpeg_error_exit;
    volatile int result = -1;
    if (setjmp(error.escape) == 0) {
        jpeg_create_decompress(&decoder);
        jpeg_stdio_src(&decoder, file);
        jpeg_read_header(&decoder, TRUE);
        if (decoder.image_width <= PHOTO_SIZE_LIMIT && decoder.image_height <= PHOTO_SIZE_LIMIT) {
            decoder.out_color_space = JCS_EXT_BGRA;
            decoder.scale_num = 1;
            decoder.scale_denom = jpeg_scale_denominator(&decoder, size);
            result = jpeg_rows_read(&decoder, photo);
        }
    }
    jpeg_destroy_decompress(&decoder);
    fclose(file);
    return result;
}

static int photo_read(const char *path, int size, photo_t *photo) {
    unsigned char signature[SIGNATURE_LENGTH] = { 0 };
    FILE *file = fopen(path, "rbe");
    if (!file) return -1;
    size_t read = fread(signature, 1, sizeof(signature), file);
    fclose(file);
    if (read != sizeof(signature)) return -1;
    if (memcmp(signature, png_signature, sizeof(signature)) == 0) return png_read(path, photo);
    if (memcmp(signature, jpeg_signature, sizeof(signature)) == 0) return jpeg_read(path, size, photo);
    return -1;
}

/* An empty size x size image whose pixels the toolkit owns. */
static toolkit_image_t *image_create(int size) {
    toolkit_image_t *image = calloc(1, sizeof(*image));
    if (!image) return NULL;
    image->memory = calloc((size_t)size * (size_t)size, sizeof(uint32_t));
    if (image->memory) image->pixels = pixman_image_create_bits(PIXMAN_a8r8g8b8, size, size, image->memory, size * (int)sizeof(uint32_t));
    if (image->pixels) return image;
    toolkit_image_close(image);
    return NULL;
}

/* The centre square of the photo, scaled to size x size: the transform maps each target pixel into the photo. */
static toolkit_image_t *photo_square(const photo_t *photo, int size) {
    pixman_image_t *source = pixman_image_create_bits(PIXMAN_a8r8g8b8, photo->width, photo->height, photo->pixels, photo->width * (int)sizeof(uint32_t));
    toolkit_image_t *image = source ? image_create(size) : NULL;
    if (!image) {
        if (source) pixman_image_unref(source);
        return NULL;
    }
    int side = photo->width < photo->height ? photo->width : photo->height;
    double scale = (double)side / size;
    pixman_transform_t transform;
    pixman_transform_init_scale(&transform, pixman_double_to_fixed(scale), pixman_double_to_fixed(scale));
    transform.matrix[0][2] = pixman_double_to_fixed((photo->width - side) / 2.0);
    transform.matrix[1][2] = pixman_double_to_fixed((photo->height - side) / 2.0);
    pixman_image_set_transform(source, &transform);
    image_filter(source, 1 / scale, 1 / scale);
    pixman_image_composite32(PIXMAN_OP_SRC, source, NULL, image->pixels, 0, 0, 0, 0, 0, 0, size, size);
    pixman_image_unref(source);
    return image;
}

toolkit_image_t *toolkit_image_load(const char *path, int size) {
    photo_t photo = { NULL, 0, 0 };
    toolkit_image_t *image = size > 0 && size <= IMAGE_SIZE_LIMIT && photo_read(path, size, &photo) == 0 ? photo_square(&photo, size) : NULL;
    free(photo.pixels);
    return image;
}

int toolkit_image_save(const toolkit_image_t *image, const char *path) {
    int width = pixman_image_get_width(image->pixels), height = pixman_image_get_height(image->pixels);
    photo_t straight = { malloc((size_t)width * (size_t)height * sizeof(uint32_t)), width, height };
    if (!straight.pixels) return -1;
    const uint32_t *source = pixman_image_get_data(image->pixels);
    int stride = pixman_image_get_stride(image->pixels) / (int)sizeof(uint32_t);
    for (int row = 0; row < height; row++)
        for (int column = 0; column < width; column++) {
            uint32_t pixel = source[row * stride + column], alpha = pixel >> ALPHA_SHIFT;
            uint32_t red = alpha ? ((pixel >> 16) & 0xFF) * CHANNEL_MAXIMUM / alpha : 0, green = alpha ? ((pixel >> 8) & 0xFF) * CHANNEL_MAXIMUM / alpha : 0;
            uint32_t blue = alpha ? (pixel & 0xFF) * CHANNEL_MAXIMUM / alpha : 0;
            straight.pixels[row * width + column] = (alpha << ALPHA_SHIFT) | (red << 16) | (green << 8) | blue;
        }
    png_image output = { .version = PNG_IMAGE_VERSION, .width = (png_uint_32)width, .height = (png_uint_32)height, .format = PNG_FORMAT_BGRA };
    int result = png_image_write_to_file(&output, path, 0, straight.pixels, 0, NULL) ? 0 : -1;
    free(straight.pixels);
    return result;
}
