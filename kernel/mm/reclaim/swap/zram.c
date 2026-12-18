/* kernel/mm/reclaim/swap/zram.c — compressed swap in RAM, on by default (see docs/kernel/memory.md, "Swap"). */
#include "zram.h"
#include "swap.h"
#include "mm/heap/heap.h"
#include "mm/physical/pmm.h"
#include "lib/compression/lz4.h"
#include "hal/platform/serial.h"

#define PAGE_BYTES           4096
#define STORED_MAXIMUM       3072        /* a page that compresses worse is kept as it is (Linux huge_class_size) */
#define ZRAM_PRIORITY        100         /* systemd zram-generator default */
#define ZRAM_RAM_DIVISOR     2           /* size: half of RAM */
#define KILOBYTES_PER_PAGE   4

typedef struct {
    uint8_t *data;
    uint16_t length;                     /* bytes in data; PAGE_BYTES (stored as 0) means uncompressed */
    uint8_t  stored;
} zram_slot_t;

static uint16_t compression_table[LZ4_HASH_ENTRIES];
static uint8_t  compression_buffer[STORED_MAXIMUM];

static void bytes_copy(uint8_t *destination, const uint8_t *source, uint32_t length) {
    for (uint32_t index = 0; index < length; index++) destination[index] = source[index];
}

/* Runs under the kernel lock and never sleeps, so one compression buffer serves every caller. */
static int zram_write(swap_area_t *area, uint64_t slot, const void *page) {
    zram_slot_t *state = swap_backend_slot(area, slot);
    lz4_stream_t stream = { page, PAGE_BYTES, compression_buffer, STORED_MAXIMUM };
    uint32_t length = lz4_compress(&stream, compression_table);
    uint32_t stored_length = length ? length : PAGE_BYTES;
    uint8_t *data = kmalloc(stored_length);
    if (!data) return -1;
    bytes_copy(data, length ? compression_buffer : page, stored_length);
    *state = (zram_slot_t){ .data = data, .length = (uint16_t)(length ? length : 0), .stored = 1 };
    return 0;
}

static int zram_read(swap_area_t *area, uint64_t slot, void *const *pages, uint32_t count) {
    (void)count;   /* zram does not sleep, so swap asks for one page at a time */
    const zram_slot_t *state = swap_backend_slot(area, slot);
    if (!state->stored) return -1;
    if (!state->length) {
        bytes_copy(pages[0], state->data, PAGE_BYTES);
        return 0;
    }
    lz4_stream_t stream = { state->data, state->length, pages[0], PAGE_BYTES };
    return lz4_decompress(&stream) == PAGE_BYTES ? 0 : -1;
}

static void zram_release(swap_area_t *area, uint64_t slot) {
    zram_slot_t *state = swap_backend_slot(area, slot);
    kfree(state->data);
    *state = (zram_slot_t){ 0 };
}

static const swap_backend_t zram_backend = {
    .type = "partition", .slot_bytes = sizeof(zram_slot_t), .sleeps = 0,
    .write = zram_write, .read = zram_read, .release = zram_release,
};

void zram_initialize(void) {
    uint64_t pages = pmm_total_pages() / ZRAM_RAM_DIVISOR;
    swap_area_description_t description = {
        .name = "/dev/zram0", .backend = &zram_backend, .slot_count = pages + 1, .priority = ZRAM_PRIORITY,
    };
    if (swap_area_add(&description) < 0) return;
    serial_puts("[SWAP] zram0: ");
    serial_put_decimal(pages * KILOBYTES_PER_PAGE);
    serial_puts(" kB, lz4, priority 100\n");
}
