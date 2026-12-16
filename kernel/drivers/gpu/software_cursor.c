/* kernel/drivers/gpu/software_cursor.c — mouse pointer drawn on the framebuffer until the compositor draws its own (backlog REV-19). */
#include "software_cursor.h"
#include "fb.h"
#include <stddef.h>
#include <stdint.h>

#define CURSOR_WIDTH   12
#define CURSOR_HEIGHT  19
#define OUTLINE_COLOR  0xFFFFFF
#define FILL_COLOR     0x222222

enum { TRANSPARENT, OUTLINE, FILL };

static const uint8_t cursor_shape[CURSOR_HEIGHT][CURSOR_WIDTH] = {
    {1,0,0,0,0,0,0,0,0,0,0,0},
    {1,1,0,0,0,0,0,0,0,0,0,0},
    {1,2,1,0,0,0,0,0,0,0,0,0},
    {1,2,2,1,0,0,0,0,0,0,0,0},
    {1,2,2,2,1,0,0,0,0,0,0,0},
    {1,2,2,2,2,1,0,0,0,0,0,0},
    {1,2,2,2,2,2,1,0,0,0,0,0},
    {1,2,2,2,2,2,2,1,0,0,0,0},
    {1,2,2,2,2,2,2,2,1,0,0,0},
    {1,2,2,2,2,2,1,1,1,0,0,0},
    {1,2,2,1,2,2,1,0,0,0,0,0},
    {1,2,1,0,1,2,2,1,0,0,0,0},
    {1,1,0,0,1,2,2,1,0,0,0,0},
    {0,0,0,0,0,1,2,2,1,0,0,0},
    {0,0,0,0,0,1,2,2,1,0,0,0},
    {0,0,0,0,0,0,1,2,2,1,0,0},
    {0,0,0,0,0,0,1,2,2,1,0,0},
    {0,0,0,0,0,0,0,1,1,0,0,0},
    {0,0,0,0,0,0,0,0,0,0,0,0},
};

static int cursor_x, cursor_y;
static uint32_t saved_pixels[CURSOR_HEIGHT][CURSOR_WIDTH];   /* the framebuffer under the cursor */

/* The framebuffer pixel at (x, y), or NULL outside the screen. */
static uint32_t *pixel_address(int x, int y) {
    uint8_t *base = fb_get_base();
    if (!base || x < 0 || y < 0 || (uint64_t)x >= fb_get_width() || (uint64_t)y >= fb_get_height()) return NULL;
    return (uint32_t *)(base + (uint64_t)y * fb_get_pitch()) + x;
}

static void cursor_save_and_draw(void) {
    for (int row = 0; row < CURSOR_HEIGHT; row++)
        for (int column = 0; column < CURSOR_WIDTH; column++) {
            uint32_t *pixel = pixel_address(cursor_x + column, cursor_y + row);
            if (!pixel) continue;
            saved_pixels[row][column] = *pixel;
            uint8_t shape = cursor_shape[row][column];
            if (shape != TRANSPARENT) *pixel = shape == OUTLINE ? OUTLINE_COLOR : FILL_COLOR;
        }
}

static void cursor_restore(void) {
    for (int row = 0; row < CURSOR_HEIGHT; row++)
        for (int column = 0; column < CURSOR_WIDTH; column++) {
            uint32_t *pixel = pixel_address(cursor_x + column, cursor_y + row);
            if (pixel) *pixel = saved_pixels[row][column];
        }
}

void software_cursor_initialize(int x, int y) {
    cursor_x = x;
    cursor_y = y;
    cursor_save_and_draw();
}

void software_cursor_move(int x, int y) {
    cursor_restore();
    cursor_x = x;
    cursor_y = y;
    cursor_save_and_draw();
}
