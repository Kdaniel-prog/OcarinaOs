#include "handle.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/mm/vmm.h"
#include "../../hal/serial.h"
#include <stdint.h>
#include <stddef.h>

handle_table_t *handle_table_create(void) {
    void *phys = pmm_alloc();
    if (!phys) return NULL;

    handle_table_t *ht = phys_to_virt((uint64_t)phys);

    // Zero all entries
    for (int i = 0; i < HANDLE_TABLE_MAX; i++) {
        ht->entries[i].type   = HANDLE_TYPE_NONE;
        ht->entries[i].flags  = 0;
        ht->entries[i].object = NULL;
    }

    // Index 0 = invalid (HANDLE 0 is always invalid in NT)
    // Predefined pseudo-handles (STDIN/STDOUT/STDERR/CURRENT_PROCESS)
    // are handled directly by syscall implementations, not via this table.
    return ht;
}

handle_entry_t *handle_table_get(handle_table_t *ht, uint64_t handle) {
    if (!ht) return NULL;
    // NT HANDLE values are indices * 4 (handles are 4-byte aligned indices)
    uint64_t index = handle >> 2;
    if (index == 0 || index >= HANDLE_TABLE_MAX) return NULL;
    if (ht->entries[index].type == HANDLE_TYPE_NONE) return NULL;
    return &ht->entries[index];
}
