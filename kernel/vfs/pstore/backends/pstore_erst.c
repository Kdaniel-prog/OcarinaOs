/* kernel/vfs/pstore/backends/pstore_erst.c — Linux drivers/acpi/apei/erst.c: ACPI Error Record Serialization Table backend of pstore (see docs/kernel/crash-capture.md). */
#include "vfs/pstore/pstore_backend.h"
#include "hal/platform/acpi/acpi.h"
#include "hal/platform/firmware.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"
#include "hal/cpu/port_io.h"
#include "hal/cpu/spinlock.h"
#include "mm/heap/heap.h"
#include "mm/virtual/vmm.h"
#include "compatibility/linux/linux_uapi.h"
#include <stddef.h>

#define ERST_SIGNATURE            "ERST"
#define TABLE_HEADER_SIZE         36
#define INVALID_RECORD_ID         0xFFFFFFFFFFFFFFFFULL
#define RECORD_IDENTIFIER_LIMIT   1024   /* record IDs listed at boot */
#define MAPPED_PAGE_LIMIT         8
#define PAGE_SIZE                 4096
#define FIRMWARE_TIMEOUT_NS       1000000ULL   /* firmware answers within 1 ms */
#define FIRMWARE_MAX_STALL_US     50
#define NANOSECONDS_PER_MILLISECOND 1000000ULL
#define EXEC_SET_IP               1      /* an instruction moved the instruction pointer itself */

/* ERST actions (ACPI 6.5 table 18.x) */
enum {
    ACTION_BEGIN_WRITE = 0, ACTION_BEGIN_READ, ACTION_BEGIN_CLEAR, ACTION_END, ACTION_SET_RECORD_OFFSET,
    ACTION_EXECUTE_OPERATION, ACTION_CHECK_BUSY_STATUS, ACTION_GET_COMMAND_STATUS, ACTION_GET_RECORD_ID,
    ACTION_SET_RECORD_ID, ACTION_GET_RECORD_COUNT, ACTION_BEGIN_DUMMY_WRITE, ACTION_UNUSED,
    ACTION_GET_ERROR_RANGE, ACTION_GET_ERROR_LENGTH, ACTION_GET_ERROR_ATTRIBUTES, ACTION_EXECUTE_TIMINGS,
};

enum {
    INSTRUCTION_READ_REGISTER = 0, INSTRUCTION_READ_REGISTER_VALUE, INSTRUCTION_WRITE_REGISTER,
    INSTRUCTION_WRITE_REGISTER_VALUE, INSTRUCTION_NOOP, INSTRUCTION_LOAD_VAR1, INSTRUCTION_LOAD_VAR2,
    INSTRUCTION_STORE_VAR1, INSTRUCTION_ADD, INSTRUCTION_SUBTRACT, INSTRUCTION_ADD_VALUE, INSTRUCTION_SUBTRACT_VALUE,
    INSTRUCTION_STALL, INSTRUCTION_STALL_WHILE_TRUE, INSTRUCTION_SKIP_NEXT_IF_TRUE, INSTRUCTION_GOTO,
    INSTRUCTION_SET_SOURCE_BASE, INSTRUCTION_SET_DESTINATION_BASE, INSTRUCTION_MOVE_DATA,
};

#define FLAG_PRESERVE_REGISTER    0x01
#define SPACE_SYSTEM_MEMORY       0
#define SPACE_SYSTEM_IO           1

#define STATUS_SUCCESS            0
#define STATUS_NOT_ENOUGH_SPACE   1
#define STATUS_HARDWARE_NOT_AVAILABLE 2
#define STATUS_RECORD_STORE_EMPTY 4
#define STATUS_RECORD_NOT_FOUND   5

#define RANGE_SLOW                0x0004
#define RANGE_NVRAM               0x0002
#define TIMING_MAXIMUM_SHIFT      32

typedef struct __attribute__((packed)) {
    uint8_t  space_id, bit_width, bit_offset, access_width;
    uint64_t address;
} generic_address_t;

typedef struct __attribute__((packed)) {
    uint8_t           action, instruction, flags, reserved;
    generic_address_t register_region;
    uint64_t          value, mask;
} table_entry_t;

typedef struct __attribute__((packed)) {
    uint8_t  header[TABLE_HEADER_SIZE];
    uint32_t header_length, reserved, entries;
} erst_table_t;

/* Common Platform Error Record (UEFI appendix N) as Linux's erst-pstore writes it. */
typedef struct __attribute__((packed)) {
    char     signature[4];
    uint16_t revision;
    uint32_t signature_end;
    uint16_t section_count;
    uint32_t error_severity, validation_bits, record_length;
    uint64_t timestamp;
    firmware_guid_t platform_id, partition_id, creator_id, notification_type;
    uint64_t record_id;
    uint32_t flags;
    uint64_t persistence_information;
    uint8_t  reserved[12];
} cper_header_t;

typedef struct __attribute__((packed)) {
    uint32_t section_offset, section_length;
    uint16_t revision;
    uint8_t  validation_bits, reserved;
    uint32_t flags;
    firmware_guid_t section_type, fru_id;
    uint32_t section_severity;
    char     fru_text[20];
} cper_section_t;

typedef struct __attribute__((packed)) {
    cper_header_t  header;
    cper_section_t section;
} cper_pstore_record_t;

#define CPER_REVISION             0x0100
#define CPER_SIGNATURE_END        0xFFFFFFFFu
#define CPER_SEVERITY_FATAL       1
#define CPER_VALID_TIMESTAMP      0x2
#define CPER_FLAG_PREVIOUS_ERROR  0x2
#define CPER_SECTION_PRIMARY      0x1

static const firmware_guid_t creator_pstore = { 0x75a574e3u, 0x5052, 0x4b29, { 0x8a, 0x8e, 0xbe, 0x2c, 0x64, 0x90, 0xb8, 0x9d } };
static const firmware_guid_t notification_mce = { 0xe8f56ffeu, 0x919c, 0x4cc5, { 0xba, 0x88, 0x65, 0xab, 0xe1, 0x49, 0x13, 0xbb } };
static const firmware_guid_t section_dmesg = { 0xc197e04eu, 0xd545, 0x4a70, { 0x9c, 0x17, 0xa5, 0x54, 0x94, 0x19, 0xeb, 0x12 } };
static const firmware_guid_t section_dmesg_compressed = { 0x4f118707u, 0x04dd, 0x4055, { 0xb5, 0xdd, 0x95, 0x6d, 0x34, 0xdd, 0xfa, 0xc6 } };

typedef struct {
    uint64_t value, variable1, variable2, source_base, destination_base;
    uint32_t ip;
} context_t;

typedef struct {
    uint64_t physical_page;
    volatile uint8_t *virtual_page;
} mapped_page_t;

typedef struct {
    uint8_t begin_action;
    int     set_offset, set_record_id;
    uint64_t record_id;
} operation_t;

static const table_entry_t *entries;
static uint32_t entry_count;
static mapped_page_t mapped_pages[MAPPED_PAGE_LIMIT];
static uint32_t mapped_page_count;
static struct { uint64_t base, size; volatile uint8_t *virtual_address; uint32_t attributes; uint64_t timings; } error_range;
static spinlock_t erst_lock = SPINLOCK_INITIALIZER;
static uint64_t next_record_id;

/* ── Registers: memory through pages mapped at boot, I/O ports ───────── */

/* Registers live in pages mapped at boot; the error range is one mapping of its own. */
static volatile uint8_t *location_lookup(uint64_t address) {
    if (address >= error_range.base && address - error_range.base < error_range.size)
        return error_range.virtual_address + (address - error_range.base);
    for (uint32_t index = 0; index < mapped_page_count; index++)
        if (mapped_pages[index].physical_page == (address & ~(uint64_t)(PAGE_SIZE - 1)))
            return mapped_pages[index].virtual_page + (address & (PAGE_SIZE - 1));
    return NULL;
}

static int page_map(uint64_t address) {
    if (location_lookup(address)) return 0;
    if (mapped_page_count == MAPPED_PAGE_LIMIT) return -ENOMEM;
    uint64_t page = address & ~(uint64_t)(PAGE_SIZE - 1);
    volatile uint8_t *virtual_page = vmm_map_mmio(page, PAGE_SIZE);
    if (!virtual_page) return -ENOMEM;
    mapped_pages[mapped_page_count++] = (mapped_page_t){ page, virtual_page };
    return 0;
}

/* Linux apei_check_gar: the access width in bits, or a negative errno. */
static int register_width(const generic_address_t *region) {
    uint64_t address = region->address;
    if (!address || region->access_width < 1 || region->access_width > 4) return -EINVAL;
    int width = 1 << (region->access_width + 2);
    if (region->bit_width == 32 && !region->bit_offset && !(address & 3) && width < 32) width = 32;
    else if (region->bit_width == 64 && !region->bit_offset && !(address & 7) && width < 64) width = 64;
    if (region->bit_width + region->bit_offset > width) return -EINVAL;
    if (region->space_id != SPACE_SYSTEM_MEMORY && region->space_id != SPACE_SYSTEM_IO) return -EINVAL;
    return width;
}

static int register_read_raw(const generic_address_t *region, uint64_t *value) {
    int width = register_width(region);
    if (width < 0) return width;
    *value = 0;
    if (region->space_id == SPACE_SYSTEM_IO) {
        uint16_t port = (uint16_t)region->address;
        *value = width == 8 ? port_read8(port) : width == 16 ? port_read16(port) : port_read32(port);
        return 0;
    }
    volatile uint8_t *location = location_lookup(region->address);
    if (!location) return -EIO;
    switch (width) {
    case 8:  *value = *location; break;
    case 16: *value = *(volatile uint16_t *)location; break;
    case 32: *value = *(volatile uint32_t *)location; break;
    default: *value = *(volatile uint64_t *)location; break;
    }
    return 0;
}

static int register_write_raw(const generic_address_t *region, uint64_t value) {
    int width = register_width(region);
    if (width < 0) return width;
    if (region->space_id == SPACE_SYSTEM_IO) {
        uint16_t port = (uint16_t)region->address;
        if (width == 8) port_write8(port, (uint8_t)value);
        else if (width == 16) port_write16(port, (uint16_t)value);
        else port_write32(port, (uint32_t)value);
        return 0;
    }
    volatile uint8_t *location = location_lookup(region->address);
    if (!location) return -EIO;
    switch (width) {
    case 8:  *location = (uint8_t)value; break;
    case 16: *(volatile uint16_t *)location = (uint16_t)value; break;
    case 32: *(volatile uint32_t *)location = (uint32_t)value; break;
    default: *(volatile uint64_t *)location = value; break;
    }
    return 0;
}

static int entry_read(const table_entry_t *entry, uint64_t *value) {
    int result = register_read_raw(&entry->register_region, value);
    if (result < 0) return result;
    *value = (*value >> entry->register_region.bit_offset) & entry->mask;
    return 0;
}

static int entry_write(const table_entry_t *entry, uint64_t value) {
    uint32_t shift = entry->register_region.bit_offset;
    value = (value & entry->mask) << shift;
    if (entry->flags & FLAG_PRESERVE_REGISTER) {
        uint64_t current;
        int result = register_read_raw(&entry->register_region, &current);
        if (result < 0) return result;
        value |= current & ~(entry->mask << shift);
    }
    return register_write_raw(&entry->register_region, value);
}

/* ── The instruction interpreter ─────────────────────────────────────── */

static uint64_t operation_timeout(void) {
    uint64_t timeout = FIRMWARE_TIMEOUT_NS;
    if (error_range.attributes & RANGE_SLOW) {
        uint64_t slow = (error_range.timings >> TIMING_MAXIMUM_SHIFT) * NANOSECONDS_PER_MILLISECOND;
        if (slow > timeout) timeout = slow;
    }
    return timeout;
}

static void stall(uint64_t microseconds) {
    system_timer_delay_microseconds((uint32_t)(microseconds > FIRMWARE_MAX_STALL_US ? FIRMWARE_MAX_STALL_US : microseconds));
}

static int stall_while_true(context_t *context, const table_entry_t *entry) {
    uint64_t deadline = system_timer_nanoseconds() + operation_timeout(), value;
    for (;;) {
        int result = entry_read(entry, &value);
        if (result < 0) return result;
        if (value != context->value) return 0;
        if (system_timer_nanoseconds() > deadline) return -EIO;
        stall(context->variable1);
    }
}

static int move_data(context_t *context, const table_entry_t *entry) {
    uint64_t offset;
    int result = entry_read(entry, &offset);
    if (result < 0) return result;
    volatile uint8_t *source = location_lookup(context->source_base + offset), *destination = location_lookup(context->destination_base + offset);
    if (!source || !destination || context->variable2 > PAGE_SIZE - (offset & (PAGE_SIZE - 1))) return -EIO;
    for (uint64_t index = 0; index < context->variable2; index++) destination[index] = source[index];
    return 0;
}

static int register_instruction(context_t *context, const table_entry_t *entry) {
    uint64_t value;
    int result;
    switch (entry->instruction) {
    case INSTRUCTION_READ_REGISTER:
        result = entry_read(entry, &value);
        if (result == 0) context->value = value;
        return result;
    case INSTRUCTION_READ_REGISTER_VALUE:
        result = entry_read(entry, &value);
        if (result == 0) context->value = value == entry->value;
        return result;
    case INSTRUCTION_WRITE_REGISTER:       return entry_write(entry, context->value);
    case INSTRUCTION_WRITE_REGISTER_VALUE: context->value = entry->value; return entry_write(entry, context->value);
    case INSTRUCTION_LOAD_VAR1:            return entry_read(entry, &context->variable1);
    case INSTRUCTION_LOAD_VAR2:            return entry_read(entry, &context->variable2);
    case INSTRUCTION_STORE_VAR1:           return entry_write(entry, context->variable1);
    case INSTRUCTION_SET_SOURCE_BASE:      return entry_read(entry, &context->source_base);
    case INSTRUCTION_SET_DESTINATION_BASE: return entry_read(entry, &context->destination_base);
    default:                               return -EINVAL;
    }
}

static int arithmetic_instruction(context_t *context, const table_entry_t *entry) {
    uint64_t value;
    int result = entry_read(entry, &value);
    if (result < 0) return result;
    return entry_write(entry, entry->instruction == INSTRUCTION_ADD_VALUE ? value + context->value : value - context->value);
}

static int instruction_run(context_t *context, const table_entry_t *entry) {
    uint64_t value;
    switch (entry->instruction) {
    case INSTRUCTION_READ_REGISTER: case INSTRUCTION_READ_REGISTER_VALUE: case INSTRUCTION_WRITE_REGISTER:
    case INSTRUCTION_WRITE_REGISTER_VALUE: case INSTRUCTION_LOAD_VAR1: case INSTRUCTION_LOAD_VAR2:
    case INSTRUCTION_STORE_VAR1: case INSTRUCTION_SET_SOURCE_BASE: case INSTRUCTION_SET_DESTINATION_BASE:
        return register_instruction(context, entry);
    case INSTRUCTION_NOOP:                 return 0;
    case INSTRUCTION_ADD:                  context->variable1 += context->variable2; return 0;
    case INSTRUCTION_SUBTRACT:             context->variable1 -= context->variable2; return 0;
    case INSTRUCTION_ADD_VALUE: case INSTRUCTION_SUBTRACT_VALUE: return arithmetic_instruction(context, entry);
    case INSTRUCTION_STALL:                stall(context->value); return 0;
    case INSTRUCTION_STALL_WHILE_TRUE:     return stall_while_true(context, entry);
    case INSTRUCTION_SKIP_NEXT_IF_TRUE: {
        int result = entry_read(entry, &value);
        if (result < 0) return result;
        if (value != context->value) return 0;
        context->ip += 2;
        return EXEC_SET_IP;
    }
    case INSTRUCTION_GOTO:                 context->ip = (uint32_t)context->value; return EXEC_SET_IP;
    case INSTRUCTION_MOVE_DATA:            return move_data(context, entry);
    default:                               return -EINVAL;
    }
}

/* Linux __apei_exec_run: the entries of one action in table order, with goto and skip moving the instruction pointer. */
static int action_run(context_t *context, uint8_t action, int optional) {
    int result = -ENOENT, restart;
    context->ip = 0;
    do {
        uint32_t position = 0;
        restart = 0;
        for (uint32_t index = 0; index < entry_count && !restart; index++) {
            if (entries[index].action != action) continue;
            if (position == context->ip) {
                result = instruction_run(context, &entries[index]);
                if (result < 0) return result;
                if (result != EXEC_SET_IP) context->ip++;
            }
            position++;
            restart = context->ip < position;
        }
    } while (restart);
    return !optional && result < 0 ? result : 0;
}

static int action_output(context_t *context, uint8_t action, uint64_t *output) {
    int result = action_run(context, action, 0);
    if (result == 0) *output = context->value;
    return result;
}

static int command_status_error(uint64_t status) {
    switch (status) {
    case STATUS_SUCCESS:                   return 0;
    case STATUS_HARDWARE_NOT_AVAILABLE:    return -ENODEV;
    case STATUS_NOT_ENOUGH_SPACE:          return -ENOSPC;
    case STATUS_RECORD_STORE_EMPTY: case STATUS_RECORD_NOT_FOUND: return -ENOENT;
    default:                               return -EINVAL;
    }
}

/* Waits for CHECK_BUSY_STATUS to clear: the firmware handshake, bounded by the table's timing. */
static int wait_until_idle(context_t *context) {
    uint64_t deadline = system_timer_nanoseconds() + operation_timeout(), busy = 0;
    for (;;) {
        int result = action_output(context, ACTION_CHECK_BUSY_STATUS, &busy);
        if (result < 0) return result;
        if (!busy) return 0;
        if (system_timer_nanoseconds() > deadline) return -EIO;
        __asm__ volatile("pause");
    }
}

static int operation_run(const operation_t *operation) {
    context_t context = { 0 };
    int result = action_run(&context, operation->begin_action, 1);
    if (result < 0) return result;
    if (operation->set_offset) {
        context.value = 0;
        if ((result = action_run(&context, ACTION_SET_RECORD_OFFSET, 0)) < 0) return result;
    }
    if (operation->set_record_id) {
        context.value = operation->record_id;
        if ((result = action_run(&context, ACTION_SET_RECORD_ID, 0)) < 0) return result;
    }
    if ((result = action_run(&context, ACTION_EXECUTE_OPERATION, 0)) < 0) return result;
    if ((result = wait_until_idle(&context)) < 0) return result;
    uint64_t status;
    if ((result = action_output(&context, ACTION_GET_COMMAND_STATUS, &status)) < 0) return result;
    if ((result = action_run(&context, ACTION_END, 1)) < 0) return result;
    return command_status_error(status);
}

/* ── Records ─────────────────────────────────────────────────────────── */

static int guid_equal(const void *left, const void *right) {
    const uint8_t *left_bytes = (const uint8_t *)left, *right_bytes = (const uint8_t *)right;
    for (uint64_t index = 0; index < sizeof(firmware_guid_t); index++)
        if (left_bytes[index] != right_bytes[index]) return 0;
    return 1;
}

static void bytes_copy(volatile uint8_t *destination, const uint8_t *source, uint64_t length) {
    for (uint64_t index = 0; index < length; index++) destination[index] = source[index];
}

/* Linux cper_next_record_id: unique over reboots because the first ID starts at the boot's wall-clock seconds. */
static uint64_t record_id_next(int64_t seconds) {
    if (!next_record_id) next_record_id = (uint64_t)seconds << 32;
    return ++next_record_id;
}

static void record_header_fill(cper_pstore_record_t *record, const pstore_record_t *source) {
    record->header = (cper_header_t){
        .signature = { 'C', 'P', 'E', 'R' }, .revision = CPER_REVISION, .signature_end = CPER_SIGNATURE_END, .section_count = 1,
        .error_severity = CPER_SEVERITY_FATAL, .validation_bits = CPER_VALID_TIMESTAMP,
        .record_length = (uint32_t)(sizeof(*record) + source->size), .timestamp = (uint64_t)source->time_seconds,
        .creator_id = creator_pstore, .notification_type = notification_mce,
        .record_id = record_id_next(source->time_seconds), .flags = CPER_FLAG_PREVIOUS_ERROR,
        .persistence_information = 'E' | 'R' << 8,
    };
    record->section = (cper_section_t){
        .section_offset = sizeof(*record), .section_length = (uint32_t)source->size, .revision = CPER_REVISION,
        .flags = CPER_SECTION_PRIMARY, .section_type = source->compressed ? section_dmesg_compressed : section_dmesg,
        .section_severity = CPER_SEVERITY_FATAL,
    };
}

static int erst_write(const pstore_record_t *record, const char *buffer) {
    if (!spinlock_try_acquire(&erst_lock)) return -EBUSY;
    cper_pstore_record_t header;
    record_header_fill(&header, record);
    bytes_copy(error_range.virtual_address, (const uint8_t *)&header, sizeof(header));
    bytes_copy(error_range.virtual_address + sizeof(header), (const uint8_t *)buffer, record->size);
    int result = operation_run(&(operation_t){ .begin_action = ACTION_BEGIN_WRITE, .set_offset = 1 });
    spinlock_release(&erst_lock);
    return result;
}

static int erst_erase(const pstore_record_t *record) {
    uint64_t flags = spinlock_acquire_save(&erst_lock);
    int result = operation_run(&(operation_t){ .begin_action = ACTION_BEGIN_CLEAR, .set_record_id = 1, .record_id = record->id });
    spinlock_release_restore(&erst_lock, flags);
    return result == -ENOENT ? 0 : result;
}

static pstore_backend_t erst_backend = { .name = "erst", .write = erst_write, .erase = erst_erase };

/* Reads one stored record into the error range and lists it when a pstore wrote it. */
static int record_load(uint64_t record_id) {
    int result = operation_run(&(operation_t){ .begin_action = ACTION_BEGIN_READ, .set_offset = 1, .set_record_id = 1, .record_id = record_id });
    if (result < 0) return result;
    cper_pstore_record_t header;
    for (uint64_t index = 0; index < sizeof(header); index++) ((uint8_t *)&header)[index] = error_range.virtual_address[index];
    int valid = header.header.signature[0] == 'C' && header.header.signature[1] == 'P' && header.header.signature[2] == 'E' &&
                header.header.signature[3] == 'R' && header.header.record_length >= sizeof(header) &&
                header.header.record_length <= error_range.size && guid_equal(&header.header.creator_id, &creator_pstore) &&
                header.section.section_offset == sizeof(header) &&
                header.section.section_length == header.header.record_length - sizeof(header);
    if (!valid) return 0;
    pstore_record_t record = { .type = PSTORE_TYPE_DMESG, .id = record_id, .size = header.section.section_length,
                               .compressed = guid_equal(&header.section.section_type, &section_dmesg_compressed) };
    if (header.header.validation_bits & CPER_VALID_TIMESTAMP) record.time_seconds = (int64_t)header.header.timestamp;
    record.data = kmalloc(record.size);
    if (!record.data) return -ENOMEM;
    for (uint64_t index = 0; index < record.size; index++) record.data[index] = (char)error_range.virtual_address[sizeof(header) + index];
    pstore_record_add(&record);
    return 0;
}

/* GET_RECORD_ID walks the store and wraps around: stop at the invalid ID or at the first one again. */
static void records_load(void) {
    context_t context = { 0 };
    uint64_t first = INVALID_RECORD_ID, previous = INVALID_RECORD_ID, id = INVALID_RECORD_ID;
    for (int count = 0; count < RECORD_IDENTIFIER_LIMIT; count++) {
        if (action_output(&context, ACTION_GET_RECORD_ID, &id) < 0 || id == INVALID_RECORD_ID || id == previous || id == first) break;
        if (first == INVALID_RECORD_ID) first = id;
        previous = id;
        if (record_load(id) == -ENOMEM) break;
    }
}

/* ── Table and error range ───────────────────────────────────────────── */

static int table_check(const erst_table_t *table, uint32_t length) {
    uint32_t body = sizeof(*table) - TABLE_HEADER_SIZE;
    if (table->header_length != body && table->header_length != sizeof(*table)) return -EINVAL;
    if (length < sizeof(*table)) return -EINVAL;
    return table->entries == (length - sizeof(*table)) / sizeof(table_entry_t) ? 0 : -EINVAL;
}

/* The registers are mapped now, so a panic never has to map memory. */
static int registers_map(void) {
    for (uint32_t index = 0; index < entry_count; index++) {
        const generic_address_t *region = &entries[index].register_region;
        if (region->space_id == SPACE_SYSTEM_MEMORY && region->address && page_map(region->address) < 0) return -ENOMEM;
    }
    return 0;
}

static int error_range_read(void) {
    context_t context = { 0 };
    uint64_t attributes;
    int result = action_output(&context, ACTION_GET_ERROR_RANGE, &error_range.base);
    if (result == 0) result = action_output(&context, ACTION_GET_ERROR_LENGTH, &error_range.size);
    if (result == 0) result = action_output(&context, ACTION_GET_ERROR_ATTRIBUTES, &attributes);
    if (result < 0) return result;
    error_range.attributes = (uint32_t)attributes;
    result = action_output(&context, ACTION_EXECUTE_TIMINGS, &error_range.timings);
    if (result == -ENOENT) error_range.timings = 0;
    else if (result < 0) return result;
    return 0;
}

const pstore_backend_t *pstore_erst_initialize(void) {
    const erst_table_t *table = acpi_static_table_find(ERST_SIGNATURE);
    if (!table) return NULL;
    uint32_t length = *(const uint32_t *)(table->header + 4);
    if (table_check(table, length) < 0) { serial_puts("[ERST] table is invalid\n"); return NULL; }
    entries = (const table_entry_t *)(table + 1);
    entry_count = table->entries;
    if (registers_map() < 0 || error_range_read() < 0) { serial_puts("[ERST] the firmware does not answer\n"); return NULL; }
    if ((error_range.attributes & RANGE_NVRAM) || error_range.size <= sizeof(cper_pstore_record_t)) {
        serial_puts("[ERST] NVRAM error log address range is not supported\n");
        return NULL;
    }
    error_range.virtual_address = vmm_map_mmio(error_range.base, error_range.size);
    if (!error_range.virtual_address) return NULL;
    erst_backend.buffer_size = error_range.size - sizeof(cper_pstore_record_t);
    records_load();
    return &erst_backend;
}
