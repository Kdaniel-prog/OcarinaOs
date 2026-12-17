/* distribution/desktop/toolkit/image.c — raw premultiplied ARGB images made at build time (tools/make_logo_image.py), scaled by pixman. */
#include "toolkit_private.h"
#include <fcntl.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define IMAGE_MAGIC         "OCIM"
#define IMAGE_MAGIC_LENGTH  4
#define IMAGE_SIZE_LIMIT    4096
#define SUBSAMPLE_BITS      4

typedef struct {
    char     magic[IMAGE_MAGIC_LENGTH];
    uint32_t width, height;
} image_header_t;

struct toolkit_image {
    void           *mapping;
    size_t          size;
    pixman_image_t *pixels;
};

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
        *image = (toolkit_image_t){ mapping, size, pixman_image_create_bits(PIXMAN_a8r8g8b8, (int)header->width, (int)header->height,
                                                                            (uint32_t *)(header + 1), (int)(header->width * sizeof(uint32_t))) };
        if (image->pixels) return image;
        free(image);
    }
    munmap(mapping, size);
    return NULL;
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

void toolkit_draw_image(toolkit_canvas_t *canvas, const toolkit_image_t *image, const toolkit_rectangle_t *area) {
    if (!image) return;
    int left = (int)lroundf(area->x * canvas->scale), top = (int)lroundf(area->y * canvas->scale);
    int width = (int)lroundf(area->width * canvas->scale), height = (int)lroundf(area->height * canvas->scale);
    if (width <= 0 || height <= 0) return;
    double scale_x = (double)width / pixman_image_get_width(image->pixels), scale_y = (double)height / pixman_image_get_height(image->pixels);
    pixman_transform_t transform;
    pixman_transform_init_scale(&transform, pixman_double_to_fixed(1 / scale_x), pixman_double_to_fixed(1 / scale_y));
    pixman_image_set_transform(image->pixels, &transform);
    image_filter(image->pixels, scale_x, scale_y);
    pixman_image_composite32(PIXMAN_OP_OVER, image->pixels, NULL, canvas->image, 0, 0, 0, 0, left, top, width, height);
}
