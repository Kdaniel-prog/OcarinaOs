/* kernel/vfs/pstore/backends/pstore_ram.c — Linux fs/pstore/ram.c (ramoops): dump zones in RAM that a warm reset keeps (see docs/kernel/crash-capture.md). */
#include "vfs/pstore/pstore.h"
#include "vfs/pstore/pstore_backend.h"
#include "core/boot_parameters.h"
#include "mm/heap/heap.h"
#include "mm/physical/pmm.h"
#include "mm/virtual/vmm.h"
#include "hal/platform/limine/limine_requests.h"
#include "compatibility/linux/linux_uapi.h"
#include <stddef.h>

#define DEFAULT_MEMORY_ADDRESS 0x0F000000ULL   /* 240 MiB: low enough for small machines, away from Limine's top-down allocations */
#define DEFAULT_MEMORY_SIZE    0x10000ULL
#define MINIMUM_RECORD_SIZE    4096ULL         /* MIN_MEM_SIZE, also the record_size default */
#define PERSISTENT_RAM_SIG     0x43474244u     /* "DBGC", xor the zone type (0 for dmesg) */
#define KERNMSG_HEADER         "===="
#define HEADER_CAPACITY        36              /* "====" + seconds + "." + 6 digits + "-D\n" */

/* struct persistent_ram_buffer at the start of every zone. */
typedef struct {
    uint32_t signature;
    uint32_t start;    /* next write position in data */
    uint32_t size;     /* valid bytes in data */
    uint8_t  data[];
} persistent_ram_buffer_t;

static uint64_t region_base;
static uint64_t record_size;
static uint32_t zone_count;
static uint32_t dump_write_zone;

static persistent_ram_buffer_t *zone_buffer(uint32_t zone) {
    return phys_to_virt(region_base + zone * record_size);
}

static uint64_t zone_data_size(void) { return record_size - sizeof(persistent_ram_buffer_t); }

static void zone_zap(persistent_ram_buffer_t *buffer) {
    buffer->start = 0;
    buffer->size = 0;
}

static int region_usable(uint64_t base, uint64_t size) {
    struct limine_memmap_response *memmap = limine_memmap_request.response;
    for (uint64_t index = 0; memmap && index < memmap->entry_count; index++) {
        struct limine_memmap_entry *entry = memmap->entries[index];
        if (entry->type == LIMINE_MEMMAP_USABLE && base >= entry->base && base + size <= entry->base + entry->length) return 1;
    }
    return 0;
}

static uint64_t round_down_power_of_two(uint64_t value) {
    uint64_t power = 1;
    while (power <= value / 2) power *= 2;
    return value ? power : 0;
}

void pstore_reserve_memory(void) {
    uint64_t base = (uint64_t)boot_parameters_integer("ramoops.mem_address", (int64_t)DEFAULT_MEMORY_ADDRESS);
    uint64_t size = (uint64_t)boot_parameters_integer("ramoops.mem_size", (int64_t)DEFAULT_MEMORY_SIZE);
    uint64_t record = round_down_power_of_two((uint64_t)boot_parameters_integer("ramoops.record_size", MINIMUM_RECORD_SIZE));
    if (record < MINIMUM_RECORD_SIZE || size < record || base + size < base || !region_usable(base, size)) return;
    region_base = base;
    record_size = record;
    zone_count = (uint32_t)(size / record);
    pmm_reserve_before_init(base, size);
}

static void append_padded_microseconds(pstore_text_t *text, uint64_t microseconds) {
    char digits[7];
    for (int index = 5; index >= 0; index--, microseconds /= 10) digits[index] = (char)('0' + microseconds % 10);
    digits[6] = '\0';
    pstore_text_append(text, digits);
}

/* persistent_ram_write into a zapped zone: the zone is a ring, start wraps to 0 when the data fills it exactly. */
static void zone_write(persistent_ram_buffer_t *buffer, const char *source, uint64_t length) {
    for (uint64_t index = 0; index < length; index++) buffer->data[buffer->size + index] = (uint8_t)source[index];
    buffer->size += (uint32_t)length;
    buffer->start = (uint32_t)(buffer->size % zone_data_size());
}

/* Only the first part of a dump is kept, so a crash is never split over zones (ramoops_pstore_write). */
static int ram_write(const pstore_record_t *record, const char *buffer) {
    if (record->type != PSTORE_TYPE_DMESG) return -EINVAL;
    if (record->part != 1) return -ENOSPC;
    persistent_ram_buffer_t *zone = zone_buffer(dump_write_zone);
    zone_zap(zone);
    char header[HEADER_CAPACITY];
    pstore_text_t text = { header, 0, HEADER_CAPACITY };
    pstore_text_append(&text, KERNMSG_HEADER);
    pstore_text_append_decimal(&text, record->time_seconds);
    pstore_text_append(&text, ".");
    append_padded_microseconds(&text, record->time_nanoseconds / 1000);
    pstore_text_append(&text, record->compressed ? "-C\n" : "-D\n");
    uint64_t size = record->size;
    if (size + text.length > zone_data_size()) size = zone_data_size() - text.length;
    zone_write(zone, header, text.length);
    zone_write(zone, buffer, size);
    dump_write_zone = (dump_write_zone + 1) % zone_count;
    __asm__ volatile("wbinvd" ::: "memory");   /* the reset must find the dump in RAM, not in a cache */
    return 0;
}

static int ram_erase(const pstore_record_t *record) {
    if (record->id >= zone_count) return -EINVAL;
    zone_zap(zone_buffer((uint32_t)record->id));
    return 0;
}

static pstore_backend_t ram_backend = { .name = "ramoops", .write = ram_write, .erase = ram_erase };   /* buffer_size: one zone */

/* "====%lld.%lu-%c\n" or "====%lld.%lu\n": the header length, 0 when the zone has no valid header. */
static uint64_t header_parse(const char *log, uint64_t length, pstore_record_t *record) {
    if (length < sizeof(KERNMSG_HEADER) || log[0] != '=' || log[1] != '=' || log[2] != '=' || log[3] != '=') return 0;
    char text[HEADER_CAPACITY + 1];
    uint64_t copied = length < HEADER_CAPACITY ? length : HEADER_CAPACITY;
    for (uint64_t index = 0; index < copied; index++) text[index] = log[index];
    text[copied] = '\0';
    uint64_t seconds, microseconds;
    const char *cursor = pstore_parse_decimal(text + 4, &seconds);
    if (!cursor || *cursor != '.' || !(cursor = pstore_parse_decimal(cursor + 1, &microseconds))) return 0;
    if (cursor[0] == '-' && cursor[1] && cursor[2] == '\n') { record->compressed = cursor[1] == 'C'; cursor += 3; }
    else if (cursor[0] == '\n') cursor += 1;
    else return 0;
    record->time_seconds = (int64_t)seconds;
    record->time_nanoseconds = microseconds * 1000;
    return (uint64_t)(cursor - text);
}

/* persistent_ram_save_old plus ramoops_read_kmsg_hdr for one dmesg zone. */
static void zone_load(uint32_t zone) {
    persistent_ram_buffer_t *buffer = zone_buffer(zone);
    if (buffer->signature != PERSISTENT_RAM_SIG) { buffer->signature = PERSISTENT_RAM_SIG; zone_zap(buffer); return; }
    if (buffer->size == 0 && buffer->start == 0) return;
    if (buffer->size > zone_data_size() || buffer->start > buffer->size) { zone_zap(buffer); return; }
    char *log = kmalloc(buffer->size);
    if (!log) return;
    uint64_t tail = buffer->size - buffer->start;
    for (uint64_t index = 0; index < tail; index++) log[index] = (char)buffer->data[buffer->start + index];
    for (uint64_t index = 0; index < buffer->start; index++) log[tail + index] = (char)buffer->data[index];
    pstore_record_t record = { .type = PSTORE_TYPE_DMESG, .id = zone };
    uint64_t header_length = header_parse(log, buffer->size, &record);
    if (!header_length) { kfree(log); zone_zap(buffer); return; }
    record.size = buffer->size - header_length;
    record.data = kmalloc(record.size ? record.size : 1);
    if (record.data) for (uint64_t index = 0; index < record.size; index++) record.data[index] = log[header_length + index];
    kfree(log);
    if (record.data) pstore_record_add(&record);
}

const pstore_backend_t *pstore_ram_initialize(void) {
    if (!zone_count) return NULL;
    for (uint32_t zone = 0; zone < zone_count; zone++) zone_load(zone);
    ram_backend.buffer_size = zone_data_size();
    return &ram_backend;
}
