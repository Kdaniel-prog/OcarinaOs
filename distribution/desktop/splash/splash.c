/* distribution/desktop/splash/splash.c — boot splash: logo, progress bar and step text on /dev/fb0, fed by init (docs/kernel/boot.md). */
#include "syscall.h"
#include "splash_assets.h"
#include <stddef.h>

#define SYS_ioctl              16
#define FBIOGET_VSCREENINFO    0x4600
#define FBIOGET_FSCREENINFO    0x4602
#define OPEN_READ_WRITE        2
#define PROTECTION_READ_WRITE  3
#define MAP_SHARED_MEMORY      1
#define HIGH_RESOLUTION_HEIGHT 2000       /* 4K and up: everything is drawn twice as large */
#define BAR_WIDTH              480
#define BAR_HEIGHT             8
#define LOGO_BAR_GAP           40
#define BAR_TEXT_GAP           28
#define TEXT_COLOR             0xFFFFFF
#define BAR_TRACK_COLOR        0x1E2236   /* white at 12% over the background */
#define BAR_START_COLOR        0x4A8DFF   /* the blue and purple of the logo */
#define BAR_END_COLOR          0x9B5CFF
#define LINE_LIMIT             128
#define READ_BUFFER_SIZE       256

typedef struct {
    char     id[16];
    uint64_t memory_start;
    uint32_t memory_length, type, type_auxiliary, visual;
    uint16_t pan_x, pan_y, wrap_y, padding;
    uint32_t line_length;
    uint64_t mmio_start;
    uint32_t mmio_length, acceleration;
    uint16_t capabilities, reserved[3];
} framebuffer_fixed_t;

typedef struct {
    uint32_t width, height, virtual_width, virtual_height, x_offset, y_offset, bits_per_pixel, grayscale;
    uint32_t channels[12];
    uint32_t nonstandard, activate, height_mm, width_mm, acceleration_flags;
    uint32_t timing[8], video_mode, rotation, colorspace, reserved[4];
} framebuffer_variable_t;

_Static_assert(sizeof(framebuffer_fixed_t) == 80, "Linux fb_fix_screeninfo");
_Static_assert(sizeof(framebuffer_variable_t) == 160, "Linux fb_var_screeninfo");

typedef struct {
    uint32_t *pixels;
    uint32_t  width, height, stride;   /* stride in pixels */
    uint32_t  scale;
    uint32_t  bar_x, bar_y, text_y;
} screen_t;

typedef struct { uint32_t x, y, width, height; } rectangle_t;

static screen_t screen;

static void rectangle_fill(rectangle_t area, uint32_t color) {
    for (uint32_t row = area.y; row < area.y + area.height && row < screen.height; row++) {
        uint32_t *line = screen.pixels + (uint64_t)row * screen.stride;
        for (uint32_t column = area.x; column < area.x + area.width && column < screen.width; column++) line[column] = color;
    }
}

/* Mixes from into to by amount out of 255, per channel. */
static uint32_t color_mix(uint32_t from, uint32_t to, uint32_t amount) {
    uint32_t mixed = 0;
    for (int shift = 0; shift <= 16; shift += 8) {
        uint32_t start = (from >> shift) & 0xFF, end = (to >> shift) & 0xFF;
        mixed |= ((start * (255 - amount) + end * amount) / 255) << shift;
    }
    return mixed;
}

static void logo_draw(uint32_t left, uint32_t top) {
    for (uint32_t row = 0; row < SPLASH_LOGO_SIZE * screen.scale && top + row < screen.height; row++) {
        const uint8_t *source = splash_logo_pixels + (row / screen.scale) * SPLASH_LOGO_SIZE;
        uint32_t *line = screen.pixels + (uint64_t)(top + row) * screen.stride + left;
        for (uint32_t column = 0; column < SPLASH_LOGO_SIZE * screen.scale && left + column < screen.width; column++)
            line[column] = splash_logo_palette[source[column / screen.scale]];
    }
}

/* Inside the pill-shaped bar: the round ends are half circles of the bar's height. */
static int bar_contains(uint32_t column, uint32_t row, uint32_t width, uint32_t height) {
    uint32_t radius = height / 2;
    int64_t center_x = column < radius ? (int64_t)radius : column >= width - radius ? (int64_t)(width - radius) : (int64_t)column;
    int64_t delta_x = (int64_t)column - center_x, delta_y = (int64_t)row * 2 + 1 - (int64_t)height;
    return delta_x * delta_x * 4 + delta_y * delta_y <= (int64_t)height * height;
}

static void bar_draw(uint32_t percent) {
    uint32_t width = BAR_WIDTH * screen.scale, height = BAR_HEIGHT * screen.scale;
    uint32_t filled = width * percent / 100;
    for (uint32_t row = 0; row < height; row++) {
        uint32_t *line = screen.pixels + (uint64_t)(screen.bar_y + row) * screen.stride + screen.bar_x;
        for (uint32_t column = 0; column < width; column++) {
            uint32_t color = column < filled ? color_mix(BAR_START_COLOR, BAR_END_COLOR, column * 255 / width) : BAR_TRACK_COLOR;
            line[column] = bar_contains(column, row, width, height) ? color : SPLASH_BACKGROUND;
        }
    }
}

static const splash_glyph_t *glyph_find(char character) {
    unsigned char code = (unsigned char)character;
    if (code < SPLASH_FONT_FIRST || code > SPLASH_FONT_LAST) code = '?';
    return &splash_font_glyphs[code - SPLASH_FONT_FIRST];
}

static uint32_t text_width(const char *text) {
    uint32_t width = 0;
    for (; *text; text++) width += glyph_find(*text)->advance;
    return width * screen.scale;
}

static void glyph_draw(const splash_glyph_t *glyph, uint32_t left, uint32_t top) {
    for (uint32_t row = 0; row < (uint32_t)glyph->height * screen.scale; row++) {
        uint32_t y = top + (uint32_t)glyph->y_offset * screen.scale + row;
        if (y >= screen.height) return;
        const uint8_t *coverage = splash_font_coverage + glyph->coverage_offset + (row / screen.scale) * glyph->width;
        uint32_t *line = screen.pixels + (uint64_t)y * screen.stride;
        for (uint32_t column = 0; column < (uint32_t)glyph->width * screen.scale; column++) {
            uint32_t x = left + (uint32_t)glyph->x_offset * screen.scale + column;
            uint8_t amount = coverage[column / screen.scale];
            if (x < screen.width && amount) line[x] = color_mix(SPLASH_BACKGROUND, TEXT_COLOR, amount);
        }
    }
}

static void text_draw(const char *text) {
    rectangle_fill((rectangle_t){ 0, screen.text_y, screen.width, SPLASH_FONT_LINE_HEIGHT * screen.scale }, SPLASH_BACKGROUND);
    uint32_t width = text_width(text);
    uint32_t left = width < screen.width ? (screen.width - width) / 2 : 0;
    for (; *text; text++) {
        const splash_glyph_t *glyph = glyph_find(*text);
        glyph_draw(glyph, left, screen.text_y);
        left += glyph->advance * screen.scale;
    }
}

static int screen_open(void) {
    int descriptor = (int)sys_open("/dev/fb0", OPEN_READ_WRITE);
    if (descriptor < 0) return 0;
    framebuffer_variable_t variable;
    framebuffer_fixed_t fixed;
    int usable = sc3(SYS_ioctl, descriptor, FBIOGET_VSCREENINFO, &variable) == 0 &&
                 sc3(SYS_ioctl, descriptor, FBIOGET_FSCREENINFO, &fixed) == 0 && variable.bits_per_pixel == 32;
    void *pixels = usable ? sys_mmap(NULL, (uint64_t)fixed.line_length * variable.height, PROTECTION_READ_WRITE,
                                     MAP_SHARED_MEMORY, descriptor, 0) : (void *)-1;
    sys_close(descriptor);
    if ((int64_t)pixels < 0) return 0;
    screen = (screen_t){ pixels, variable.width, variable.height, fixed.line_length / 4,
                         variable.height >= HIGH_RESOLUTION_HEIGHT ? 2 : 1, 0, 0, 0 };
    return 1;
}

static void screen_layout_and_clear(void) {
    uint32_t scale = screen.scale;
    uint32_t block = (SPLASH_LOGO_SIZE + LOGO_BAR_GAP + BAR_HEIGHT + BAR_TEXT_GAP + SPLASH_FONT_LINE_HEIGHT) * scale;
    uint32_t top = block < screen.height ? (screen.height - block) / 2 : 0;
    uint32_t logo_width = SPLASH_LOGO_SIZE * scale, bar_width = BAR_WIDTH * scale;
    screen.bar_x = bar_width < screen.width ? (screen.width - bar_width) / 2 : 0;
    screen.bar_y = top + (SPLASH_LOGO_SIZE + LOGO_BAR_GAP) * scale;
    screen.text_y = screen.bar_y + (BAR_HEIGHT + BAR_TEXT_GAP) * scale;
    rectangle_fill((rectangle_t){ 0, 0, screen.width, screen.height }, SPLASH_BACKGROUND);
    logo_draw(logo_width < screen.width ? (screen.width - logo_width) / 2 : 0, top);
}

/* A line from init is "<percent> <text>"; an empty text keeps the current one. */
static void progress_line_apply(char *line, char *current_text) {
    uint32_t percent = 0;
    while (*line >= '0' && *line <= '9') percent = percent * 10 + (uint32_t)(*line++ - '0');
    while (*line == ' ') line++;
    if (*line) str_copy(current_text, line);
    bar_draw(percent > 100 ? 100 : percent);
    text_draw(current_text);
}

void splash_main(void);   /* entry from start.asm, ends in sys_exit */

void splash_main(void) {
    if (!screen_open()) { serial_log("[splash] no 32-bit /dev/fb0, nothing drawn\n"); sys_exit(1); }
    screen_layout_and_clear();
    static char current_text[LINE_LIMIT] = "Starting OcarinaOs";
    bar_draw(0);
    text_draw(current_text);
    serial_log("[splash] logo and progress bar drawn\n");
    char line[LINE_LIMIT], buffer[READ_BUFFER_SIZE];
    uint64_t length = 0;
    int64_t count;
    while ((count = sys_read(0, buffer, sizeof(buffer))) > 0) {
        for (int64_t index = 0; index < count; index++) {
            if (buffer[index] != '\n') { if (length + 1 < sizeof(line)) line[length++] = buffer[index]; continue; }
            line[length] = '\0';
            length = 0;
            progress_line_apply(line, current_text);
        }
    }
    serial_log("[splash] boot progress finished\n");
    sys_exit(0);
}
