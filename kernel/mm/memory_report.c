/* kernel/mm/memory_report.c — /proc/meminfo (Linux format), /proc/memory_tags and the boot memory log (see docs/memory.md). */
#include "memory_report.h"
#include "pmm.h"
#include "heap.h"
#include "vfs/page_cache.h"
#include "platform/serial.h"

#define KILOBYTES_PER_PAGE   4
#define BYTES_PER_KILOBYTE   1024
#define MEMINFO_KEY_WIDTH    16    /* Linux pads "Key:" to 16 columns, then the value to 8 */
#define MEMINFO_VALUE_WIDTH  8
#define TAG_NAME_WIDTH       22
#define TAG_COLUMN_WIDTH     12
#define DECIMAL_DIGITS_MAX   20

static const char *const tag_names[MEMORY_TAG_COUNT] = {
    [MEMORY_TAG_KERNEL]              = "kernel",
    [MEMORY_TAG_MEMORY]              = "memory",
    [MEMORY_TAG_SCHEDULER]           = "scheduler",
    [MEMORY_TAG_LINUX]               = "linux",
    [MEMORY_TAG_WINDOWS]             = "windows",
    [MEMORY_TAG_MACOS]               = "macos",
    [MEMORY_TAG_FILESYSTEM]          = "filesystem",
    [MEMORY_TAG_NETWORK]             = "network",
    [MEMORY_TAG_GRAPHICS]            = "graphics",
    [MEMORY_TAG_DRIVERS]             = "drivers",
    [MEMORY_TAG_LINUX_COMPATIBILITY] = "linux_compatibility",
};

typedef struct {
    char    *buffer;
    uint64_t capacity;
    uint64_t length;
} text_t;

static void text_character(text_t *text, char character) {
    if (text->length < text->capacity) text->buffer[text->length] = character;
    text->length++;
}

static void text_string(text_t *text, const char *string) {
    while (*string) text_character(text, *string++);
}

static void text_padding(text_t *text, uint64_t written, uint64_t width) {
    for (; written < width; written++) text_character(text, ' ');
}

static void text_left(text_t *text, const char *string, uint64_t width) {
    uint64_t written = 0;
    while (string[written]) text_character(text, string[written++]);
    text_padding(text, written, width);
}

static void text_decimal_right(text_t *text, uint64_t value, uint64_t width) {
    char digits[DECIMAL_DIGITS_MAX];
    uint64_t count = 0;
    do { digits[count++] = (char)('0' + value % 10); value /= 10; } while (value);
    text_padding(text, count, width);
    while (count) text_character(text, digits[--count]);
}

static uint64_t text_finish(text_t *text) {
    return text->length < text->capacity ? text->length : text->capacity;
}

static void meminfo_line(text_t *text, const char *key, uint64_t kilobytes) {
    text_left(text, key, MEMINFO_KEY_WIDTH);
    text_decimal_right(text, kilobytes, MEMINFO_VALUE_WIDTH);
    text_string(text, " kB\n");
}

static uint64_t heap_used_bytes(void) {
    uint64_t total = 0;
    for (int tag = 0; tag < MEMORY_TAG_COUNT; tag++) total += heap_tag_bytes((memory_tag_t)tag);
    return total;
}

uint64_t memory_report_meminfo(char *buffer, uint64_t capacity) {
    text_t text = { buffer, capacity, 0 };
    uint64_t free_kilobytes = pmm_free_pages() * KILOBYTES_PER_PAGE;
    uint64_t cached_kilobytes = page_cache_pages() * KILOBYTES_PER_PAGE;
    uint64_t slab_kilobytes = heap_capacity_bytes() / BYTES_PER_KILOBYTE;
    meminfo_line(&text, "MemTotal:",     pmm_total_pages() * KILOBYTES_PER_PAGE);
    meminfo_line(&text, "MemFree:",      free_kilobytes);
    meminfo_line(&text, "MemAvailable:", free_kilobytes + cached_kilobytes);
    meminfo_line(&text, "Buffers:",      0);
    meminfo_line(&text, "Cached:",       cached_kilobytes);
    meminfo_line(&text, "SwapCached:",   0);
    meminfo_line(&text, "Shmem:",        0);
    meminfo_line(&text, "Slab:",         slab_kilobytes);
    meminfo_line(&text, "SReclaimable:", 0);
    meminfo_line(&text, "SUnreclaim:",   slab_kilobytes);
    meminfo_line(&text, "SwapTotal:",    0);
    meminfo_line(&text, "SwapFree:",     0);
    return text_finish(&text);
}

static void tag_line(text_t *text, const char *name, uint64_t pages, uint64_t heap_bytes) {
    text_left(text, name, TAG_NAME_WIDTH);
    text_decimal_right(text, pages, TAG_COLUMN_WIDTH);
    text_decimal_right(text, heap_bytes, TAG_COLUMN_WIDTH);
    text_character(text, '\n');
}

uint64_t memory_report_tags(char *buffer, uint64_t capacity) {
    text_t text = { buffer, capacity, 0 };
    text_left(&text, "tag", TAG_NAME_WIDTH);
    text_padding(&text, 0, TAG_COLUMN_WIDTH - sizeof("pages") + 1);
    text_string(&text, "pages");
    text_padding(&text, 0, TAG_COLUMN_WIDTH - sizeof("heap_bytes") + 1);
    text_string(&text, "heap_bytes\n");
    uint64_t total_pages = 0;
    for (int tag = 0; tag < MEMORY_TAG_COUNT; tag++) {
        uint64_t pages = pmm_tag_pages((memory_tag_t)tag);
        total_pages += pages;
        tag_line(&text, tag_names[tag], pages, heap_tag_bytes((memory_tag_t)tag));
    }
    tag_line(&text, "total", total_pages, heap_used_bytes());
    return text_finish(&text);
}

void memory_report_log(void) {
    serial_puts("[MEM] free ");
    serial_put_decimal(pmm_free_pages() * KILOBYTES_PER_PAGE);
    serial_puts(" kB of ");
    serial_put_decimal(pmm_total_pages() * KILOBYTES_PER_PAGE);
    serial_puts(" kB, heap ");
    serial_put_decimal(heap_used_bytes());
    serial_puts(" bytes in use\n");
    for (int tag = 0; tag < MEMORY_TAG_COUNT; tag++) {
        uint64_t pages = pmm_tag_pages((memory_tag_t)tag), heap_bytes = heap_tag_bytes((memory_tag_t)tag);
        if (!pages && !heap_bytes) continue;
        serial_puts("[MEM]   ");
        serial_puts(tag_names[tag]);
        serial_puts(": ");
        serial_put_decimal(pages);
        serial_puts(" pages, ");
        serial_put_decimal(heap_bytes);
        serial_puts(" heap bytes\n");
    }
}
