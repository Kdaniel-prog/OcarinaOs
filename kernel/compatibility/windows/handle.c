/* kernel/compatibility/windows/handle.c — per-process NT handle table (see docs/kernel/kernel-hardening.md, "NT and Mach personalities"). */
#include "handle.h"
#include "sched/sched.h"
#include "mm/heap/heap.h"
#include <stddef.h>

#define HANDLE_TABLE_NO_FREE_SLOT    UINT32_MAX
#define HANDLE_TABLE_FIRST_CAPACITY  8
#define HANDLE_TABLE_CAPACITY_LIMIT  4096   // Linux's default hard RLIMIT_NOFILE; plenty for small PE tools
#define HANDLE_VALUE_SHIFT           2      // NT handles are multiples of 4; the low two bits are ignored, as in NT

static handle_table_t *current_table(void) {
    return sched_current()->process->pdata.windows.handle_table;
}

/* Slot index i is handle (i + 1) * 4, so 0 is never a valid handle. */
static uint64_t handle_from_index(uint32_t index) {
    return ((uint64_t)index + 1) << HANDLE_VALUE_SHIFT;
}

static handle_entry_t *entry_of(handle_table_t *table, uint64_t handle) {
    uint64_t slot = handle >> HANDLE_VALUE_SHIFT;
    if (!table || slot == 0 || slot > table->capacity) return NULL;
    handle_entry_t *entry = &table->entries[slot - 1];
    return entry->file ? entry : NULL;
}

/* Doubles the array (amortized O(1) per insert); only called with an empty free list. */
static int table_grow(handle_table_t *table) {
    uint32_t capacity = table->capacity ? table->capacity * 2 : HANDLE_TABLE_FIRST_CAPACITY;
    if (capacity > HANDLE_TABLE_CAPACITY_LIMIT) return -1;
    handle_entry_t *entries = kmalloc(capacity * sizeof(handle_entry_t));
    if (!entries) return -1;
    for (uint32_t index = 0; index < table->capacity; index++) entries[index] = table->entries[index];
    for (uint32_t index = table->capacity; index < capacity; index++) {
        entries[index].file = NULL;
        entries[index].next_free = index + 1 < capacity ? index + 1 : HANDLE_TABLE_NO_FREE_SLOT;
    }
    kfree(table->entries);
    table->first_free = table->capacity;
    table->entries = entries;
    table->capacity = capacity;
    return 0;
}

/* Allocated lazily: a PE program that opens nothing costs no table. */
static handle_table_t *current_table_create(void) {
    process_t *process = sched_current()->process;
    if (process->pdata.windows.handle_table) return process->pdata.windows.handle_table;
    handle_table_t *table = kmalloc(sizeof(handle_table_t));
    if (!table) return NULL;
    table->entries = NULL;
    table->capacity = 0;
    table->first_free = HANDLE_TABLE_NO_FREE_SLOT;
    process->pdata.windows.handle_table = table;
    return table;
}

uint64_t handle_insert(open_file_t *file) {
    handle_table_t *table = current_table_create();
    if (!table) return 0;
    if (table->first_free == HANDLE_TABLE_NO_FREE_SLOT && table_grow(table) < 0) return 0;
    uint32_t index = table->first_free;
    table->first_free = table->entries[index].next_free;
    table->entries[index].file = file;
    return handle_from_index(index);
}

open_file_t *handle_lookup(uint64_t handle) {
    handle_entry_t *entry = entry_of(current_table(), handle);
    return entry ? entry->file : NULL;
}

int handle_close(uint64_t handle) {
    handle_table_t *table = current_table();
    handle_entry_t *entry = entry_of(table, handle);
    if (!entry) return -1;
    open_file_release(entry->file);
    entry->file = NULL;
    entry->next_free = table->first_free;
    table->first_free = (uint32_t)(entry - table->entries);
    return 0;
}

void handle_table_release(process_t *process) {
    handle_table_t *table = process->pdata.windows.handle_table;
    if (!table) return;
    for (uint32_t index = 0; index < table->capacity; index++)
        if (table->entries[index].file) open_file_release(table->entries[index].file);
    kfree(table->entries);
    kfree(table);
    process->pdata.windows.handle_table = NULL;
}
