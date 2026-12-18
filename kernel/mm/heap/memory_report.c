/* kernel/mm/heap/memory_report.c — /proc/meminfo (Linux format), /proc/memory_tags and the boot memory log (see docs/kernel/memory.md). */
#include "memory_report.h"
#include "mm/physical/pmm.h"
#include "heap.h"
#include "vfs/cache/page_cache.h"
#include "hal/platform/serial.h"
#include "lib/text/text.h"
#include "mm/reclaim/overcommit.h"
#include "mm/reclaim/swap/swap.h"

#define KILOBYTES_PER_PAGE   4
#define BYTES_PER_KILOBYTE   1024
#define MEMINFO_KEY_WIDTH    16    /* Linux pads "Key:" to 16 columns, then the value to 8 */
#define MEMINFO_VALUE_WIDTH  8
#define TAG_NAME_WIDTH       22
#define TAG_COLUMN_WIDTH     12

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
    [MEMORY_TAG_LINUX_PAGES]         = "linux_pages",
    [MEMORY_TAG_CONNECTION_TRACKING] = "connection_tracking",
};

static void meminfo_line(text_t *text, const char *key, uint64_t kilobytes) {
    text_append_left_aligned(text, key, MEMINFO_KEY_WIDTH);
    text_append_decimal_padded(text, (uint64_t)kilobytes, MEMINFO_VALUE_WIDTH);
    text_append(text, " kB\n");
}

static uint64_t heap_used_bytes(void) {
    uint64_t total = 0;
    for (int tag = 0; tag < MEMORY_TAG_COUNT; tag++) total += heap_tag_bytes((memory_tag_t)tag);
    return total;
}

uint64_t memory_report_meminfo(char *buffer, uint64_t capacity) {
    text_t text = { buffer, 0, (uint32_t)capacity, 0 };
    uint64_t free_kilobytes = pmm_free_pages() * KILOBYTES_PER_PAGE;
    uint64_t cached_kilobytes = page_cache_pages() * KILOBYTES_PER_PAGE;
    uint64_t slab_kilobytes = heap_capacity_bytes() / BYTES_PER_KILOBYTE;
    meminfo_line(&text, "MemTotal:",     pmm_total_pages() * KILOBYTES_PER_PAGE);
    meminfo_line(&text, "MemFree:",      free_kilobytes);
    meminfo_line(&text, "MemAvailable:", free_kilobytes + cached_kilobytes);
    meminfo_line(&text, "Buffers:",      0);
    meminfo_line(&text, "Cached:",       cached_kilobytes);
    meminfo_line(&text, "Active(file):", (page_cache_pages() - page_cache_inactive_pages()) * KILOBYTES_PER_PAGE);
    meminfo_line(&text, "Inactive(file):", page_cache_inactive_pages() * KILOBYTES_PER_PAGE);
    meminfo_line(&text, "SwapCached:",   swap_cached_pages() * KILOBYTES_PER_PAGE);
    meminfo_line(&text, "Shmem:",        0);
    meminfo_line(&text, "Slab:",         slab_kilobytes);
    meminfo_line(&text, "SReclaimable:", 0);
    meminfo_line(&text, "SUnreclaim:",   slab_kilobytes);
    meminfo_line(&text, "SwapTotal:",    swap_total_pages() * KILOBYTES_PER_PAGE);
    meminfo_line(&text, "SwapFree:",     swap_free_pages() * KILOBYTES_PER_PAGE);
    meminfo_line(&text, "CommitLimit:",  commit_limit_pages() * KILOBYTES_PER_PAGE);
    meminfo_line(&text, "Committed_AS:", commit_committed_pages() * KILOBYTES_PER_PAGE);
    return text.length;
}

static void tag_line(text_t *text, const char *name, uint64_t pages, uint64_t heap_bytes) {
    text_append_left_aligned(text, name, TAG_NAME_WIDTH);
    text_append_decimal_padded(text, (uint64_t)pages, TAG_COLUMN_WIDTH);
    text_append_decimal_padded(text, (uint64_t)heap_bytes, TAG_COLUMN_WIDTH);
    text_append_character(text, '\n');
}

uint64_t memory_report_tags(char *buffer, uint64_t capacity) {
    text_t text = { buffer, 0, (uint32_t)capacity, 0 };
    text_append_left_aligned(&text, "tag", TAG_NAME_WIDTH);
    text_append_left_aligned(&text, "", TAG_COLUMN_WIDTH - sizeof("pages") + 1);
    text_append(&text, "pages");
    text_append_left_aligned(&text, "", TAG_COLUMN_WIDTH - sizeof("heap_bytes") + 1);
    text_append(&text, "heap_bytes\n");
    uint64_t total_pages = 0;
    for (int tag = 0; tag < MEMORY_TAG_COUNT; tag++) {
        uint64_t pages = pmm_tag_pages((memory_tag_t)tag);
        total_pages += pages;
        tag_line(&text, tag_names[tag], pages, heap_tag_bytes((memory_tag_t)tag));
    }
    tag_line(&text, "total", total_pages, heap_used_bytes());
    return text.length;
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
