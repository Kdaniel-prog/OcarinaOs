/* kernel/vfs/pstore/backends/pstore_efi.c — Linux drivers/firmware/efi/efi-pstore.c: one UEFI variable per dump part (see docs/kernel/crash-capture.md). */
#include "vfs/pstore/pstore_backend.h"
#include "hal/platform/firmware.h"
#include "mm/heap/heap.h"
#include "compatibility/linux/linux_uapi.h"
#include <stddef.h>

#define DUMP_NAME_LENGTH   66      /* DUMP_NAME_LEN, with the NUL */
#define RECORD_SIZE        1024    /* efi_pstore.record_size default */
#define NAME_BUFFER_BYTES  1024    /* GetNextVariableName buffer */
#define NAME_FIELD_LIMIT   4       /* type, part, count, time */
#define PSTORE_EFI_ATTRIBUTES \
    (FIRMWARE_VARIABLE_NON_VOLATILE | FIRMWARE_VARIABLE_BOOTSERVICE_ACCESS | FIRMWARE_VARIABLE_RUNTIME_ACCESS)

/* LINUX_EFI_CRASH_GUID {cfc8fc79-be2e-4ddc-97f0-9f98bfe298a0} */
static const firmware_guid_t crash_guid = { 0xcfc8fc79u, 0xbe2eu, 0x4ddcu, { 0x97, 0xf0, 0x9f, 0x98, 0xbf, 0xe2, 0x98, 0xa0 } };

static int guid_equal(const firmware_guid_t *left, const firmware_guid_t *right) {
    const uint8_t *left_bytes = (const uint8_t *)left, *right_bytes = (const uint8_t *)right;
    for (uint64_t index = 0; index < sizeof(firmware_guid_t); index++)
        if (left_bytes[index] != right_bytes[index]) return 0;
    return 1;
}

/* (timestamp * 100 + part) * 1000 + count, Linux generic_id. */
static uint64_t generic_id(uint64_t timestamp, uint32_t part, int32_t count) {
    return (timestamp * 100 + part) * 1000 + (uint64_t)count;
}

static int efi_write(const pstore_record_t *record, const char *buffer) {
    char name[DUMP_NAME_LENGTH] = { 0 };
    pstore_text_t text = { name, 0, DUMP_NAME_LENGTH };
    pstore_text_append(&text, "dump-type");
    pstore_text_append_decimal(&text, record->type);
    pstore_text_append(&text, "-");
    pstore_text_append_decimal(&text, record->part);
    pstore_text_append(&text, "-");
    pstore_text_append_decimal(&text, record->count);
    pstore_text_append(&text, "-");
    pstore_text_append_decimal(&text, record->time_seconds);
    pstore_text_append(&text, record->compressed ? "-C" : "-D");
    uint16_t variable_name[DUMP_NAME_LENGTH];
    for (int index = 0; index < DUMP_NAME_LENGTH; index++) variable_name[index] = (uint8_t)name[index];
    firmware_variable_t variable = { variable_name, &crash_guid, PSTORE_EFI_ATTRIBUTES, record->size, (void *)buffer };
    return firmware_variable_set(&variable);
}

static int efi_erase(const pstore_record_t *record) {
    firmware_variable_t variable = { record->backend_data, &crash_guid, PSTORE_EFI_ATTRIBUTES, 0, NULL };
    int result = firmware_variable_set(&variable);
    return result == -ENOENT ? 0 : result;
}

static const pstore_backend_t efi_backend = {
    .name = "efi_pstore", .buffer_size = RECORD_SIZE, .write = efi_write, .erase = efi_erase,
};

/* "dump-type%u-%u-%d-%llu-%c", the same without the data type, or the old "dump-type%u-%u-%llu". */
static int name_parse(const char *name, pstore_record_t *record) {
    static const char prefix[] = "dump-type";
    for (uint64_t index = 0; index < sizeof(prefix) - 1; index++)
        if (name[index] != prefix[index]) return 0;
    const char *text = name + sizeof(prefix) - 1;
    uint64_t fields[NAME_FIELD_LIMIT];
    int field_count = 0;
    char data_type = 'D';
    for (;;) {
        text = pstore_parse_decimal(text, &fields[field_count]);
        if (!text) return 0;
        field_count++;
        if (*text != '-') break;
        text++;
        if (field_count == NAME_FIELD_LIMIT) { data_type = *text; break; }
    }
    if (field_count < 3) return 0;
    record->type = (uint32_t)fields[0];
    record->part = (uint32_t)fields[1];
    record->count = field_count == 3 ? 0 : (int32_t)fields[2];
    record->time_seconds = (int64_t)fields[field_count - 1];
    record->compressed = data_type == 'C';
    record->id = generic_id(fields[field_count - 1], record->part, record->count);
    return 1;
}

static void *variable_read(uint16_t *name, uint64_t *size) {
    firmware_variable_t variable = { name, &crash_guid, 0, 0, NULL };
    if (firmware_variable_get(&variable) != -EOVERFLOW || !variable.size) return NULL;
    variable.data = kmalloc(variable.size);
    if (variable.data && firmware_variable_get(&variable) == 0) { *size = variable.size; return variable.data; }
    kfree(variable.data);
    return NULL;
}

static void record_load(uint16_t *name) {
    char ascii[DUMP_NAME_LENGTH];
    int length = 0;
    while (length < DUMP_NAME_LENGTH - 1 && name[length]) { ascii[length] = name[length] < 0x80 ? (char)name[length] : '?'; length++; }
    ascii[length] = '\0';
    pstore_record_t record = { 0 };
    if (name[length] || !name_parse(ascii, &record)) return;
    uint16_t *saved_name = kmalloc((uint64_t)(length + 1) * sizeof(uint16_t));
    record.data = variable_read(name, &record.size);
    if (!saved_name || !record.data) { kfree(saved_name); kfree(record.data); return; }
    for (int index = 0; index <= length; index++) saved_name[index] = name[index];
    record.backend_data = saved_name;
    pstore_record_add(&record);
}

const pstore_backend_t *pstore_efi_initialize(void) {
    if (!firmware_variables_initialize()) return NULL;
    uint16_t *name = kmalloc(NAME_BUFFER_BYTES);
    if (!name) return &efi_backend;
    name[0] = 0;
    firmware_guid_t guid = { 0 };
    while (firmware_variable_next_name(name, NAME_BUFFER_BYTES, &guid) == 0)
        if (guid_equal(&guid, &crash_guid)) record_load(name);
    kfree(name);
    return &efi_backend;
}
