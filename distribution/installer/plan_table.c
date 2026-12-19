/* distribution/installer/plan_table.c — applies a plan's create, format and delete lines to the GPT entries (docs/desktop/installer.md#partition-plan). */
#include "plan_table.h"

#define MEBIBYTE              (1024ull * 1024)
#define EXT4_BYTES_MAXIMUM    (8ull * 1024 * 1024 * MEBIBYTE)   /* the formatter's descriptor table covers 8 TiB */

static const uint8_t esp_type[GUID_SIZE]   = { 0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B };
static const uint8_t root_type[GUID_SIZE]  = { 0xE3, 0xBC, 0x68, 0x4F, 0xCD, 0xE8, 0xB1, 0x4D, 0x96, 0xE7, 0xFB, 0xCA, 0xF9, 0x84, 0xB7, 0x09 };
static const uint8_t home_type[GUID_SIZE]  = { 0xE1, 0xC7, 0x3A, 0x93, 0xB4, 0x2E, 0x13, 0x4F, 0xB8, 0x44, 0x0E, 0x14, 0xE2, 0xAE, 0xF9, 0x15 };
static const uint8_t swap_type[GUID_SIZE]  = { 0x6D, 0xFD, 0x57, 0x06, 0xAB, 0xA4, 0xC4, 0x43, 0x84, 0xE5, 0x09, 0x33, 0xC8, 0x4B, 0x4F, 0x4F };
static const uint8_t linux_type[GUID_SIZE] = { 0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47, 0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4 };
static const uint8_t basic_type[GUID_SIZE] = { 0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44, 0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7 };

typedef struct {
    uint64_t first, last;
} sector_range_t;

static int table_error(const char *reason, uint32_t number) {
    log_line_t line;
    log_line_begin(&line, "[installer] FAILED: plan: ");
    log_line_add(&line, reason);
    if (number) { log_line_add(&line, " (partition "); log_line_add_decimal(&line, number); log_line_add(&line, ")"); }
    log_line_emit(&line);
    return -1;
}

/* The GPT type the Discoverable Partitions Specification gives the partition's role. */
static const uint8_t *type_for(const plan_operation_t *operation) {
    if (operation->mount == PLAN_MOUNT_EFI) return esp_type;
    if (operation->mount == PLAN_MOUNT_ROOT) return root_type;
    if (operation->mount == PLAN_MOUNT_HOME) return home_type;
    if (operation->filesystem == PLAN_FILESYSTEM_SWAP) return swap_type;
    return operation->filesystem == PLAN_FILESYSTEM_FAT32 ? basic_type : linux_type;
}

static const char *name_for(const plan_operation_t *operation) {
    if (operation->mount == PLAN_MOUNT_EFI) return "EFI System Partition";
    if (operation->mount == PLAN_MOUNT_ROOT) return "OcarinaOs root";
    if (operation->mount == PLAN_MOUNT_HOME) return "OcarinaOs home";
    if (operation->filesystem == PLAN_FILESYSTEM_SWAP) return "OcarinaOs swap";
    return operation->label[0] ? operation->label : "Data";
}

static int existing_apply(gpt_table_t *table, const plan_operation_t *operation) {
    gpt_entry_t *entry = &table->entries[operation->number - 1];
    if (!gpt_entry_used(entry)) return table_error("no such partition", operation->number);
    if (operation->action == PLAN_DELETE) gpt_entry_clear(entry);
    if (operation->action == PLAN_FORMAT) gpt_entry_set_type(entry, type_for(operation));
    return 0;
}

/* The last sector a size=rest partition starting at first may take: before the next partition or the end, whole MiB. */
static uint64_t rest_end(const gpt_table_t *table, uint64_t first, uint64_t sectors_per_mebibyte) {
    uint64_t end = table->last_usable;
    for (int index = 0; index < GPT_ENTRY_LIMIT; index++) {
        const gpt_entry_t *entry = &table->entries[index];
        if (gpt_entry_used(entry) && gpt_entry_first(entry) > first && gpt_entry_first(entry) - 1 < end) end = gpt_entry_first(entry) - 1;
    }
    return (end + 1) / sectors_per_mebibyte * sectors_per_mebibyte - 1;
}

static int free_slot(const gpt_table_t *table) {
    for (int index = 0; index < GPT_ENTRY_LIMIT; index++) if (!gpt_entry_used(&table->entries[index])) return index;
    return -1;
}

static int create_apply(gpt_table_t *table, plan_operation_t *operation) {
    uint64_t sectors_per_mebibyte = MEBIBYTE / table->disk->sector_size;
    uint64_t first = operation->start * sectors_per_mebibyte;
    uint64_t last = operation->size == PLAN_SIZE_REST ? rest_end(table, first, sectors_per_mebibyte) : first + operation->size * sectors_per_mebibyte - 1;
    uint64_t ext4_sectors = EXT4_BYTES_MAXIMUM / table->disk->sector_size;
    if (operation->size == PLAN_SIZE_REST && operation->filesystem == PLAN_FILESYSTEM_EXT4 && last >= first + ext4_sectors) last = first + ext4_sectors - 1;
    if (first < table->first_usable || last > table->last_usable || last <= first) return table_error("a new partition lies outside the disk's usable area", 0);
    if (operation->filesystem == PLAN_FILESYSTEM_EXT4 && last - first + 1 > ext4_sectors) return table_error("ext4 partitions are limited to 8 TiB", 0);
    int slot = free_slot(table);
    if (slot < 0) return table_error("the partition table is full", 0);
    gpt_entry_fields_t fields = { type_for(operation), first, last, name_for(operation) };
    if (gpt_entry_create(&table->entries[slot], &fields) < 0) return table_error("no random bytes for the partition GUID", 0);
    operation->number = (uint32_t)slot + 1;
    return 0;
}

/* Every used entry must start after the one before it ends; insertion sort, as a GPT has at most 128 entries. */
static int ranges_overlap(const gpt_table_t *table) {
    sector_range_t ranges[GPT_ENTRY_LIMIT];
    int count = 0;
    for (int index = 0; index < GPT_ENTRY_LIMIT; index++) {
        const gpt_entry_t *entry = &table->entries[index];
        if (!gpt_entry_used(entry)) continue;
        sector_range_t range = { gpt_entry_first(entry), gpt_entry_last(entry) };
        int position = count++;
        for (; position > 0 && ranges[position - 1].first > range.first; position--) ranges[position] = ranges[position - 1];
        ranges[position] = range;
    }
    for (int index = 1; index < count; index++) if (ranges[index].first <= ranges[index - 1].last) return 1;
    return 0;
}

int plan_table_apply(plan_t *plan, gpt_table_t *table) {
    for (uint32_t index = 0; index < plan->operation_count; index++)
        if (plan->operations[index].action != PLAN_CREATE && existing_apply(table, &plan->operations[index]) < 0) return -1;
    for (uint32_t index = 0; index < plan->operation_count; index++)
        if (plan->operations[index].action == PLAN_CREATE && create_apply(table, &plan->operations[index]) < 0) return -1;
    return ranges_overlap(table) ? table_error("partitions overlap", 0) : 0;
}
