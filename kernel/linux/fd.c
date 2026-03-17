#include "fd.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/mm/vmm.h"
#include <stddef.h>

fd_table_t *fd_table_create(void) {
    fd_table_t *fdt = phys_to_virt((uint64_t)pmm_alloc());
    if (!fdt) return NULL;

    for (int i = 0; i < FD_MAX; i++) {
        fdt->entries[i] = (fd_entry_t){ .type = FD_NONE, .flags = 0, .offset = 0 };
    }

    // Standard streams
    fdt->entries[0] = (fd_entry_t){ .type = FD_STDIN,  .flags = 0 }; // stdin
    fdt->entries[1] = (fd_entry_t){ .type = FD_SERIAL, .flags = 0 }; // stdout
    fdt->entries[2] = (fd_entry_t){ .type = FD_SERIAL, .flags = 0 }; // stderr

    return fdt;
}

int fd_alloc(fd_table_t *fdt, fd_type_t type, uint32_t flags) {
    for (int i = 3; i < FD_MAX; i++) {
        if (fdt->entries[i].type == FD_NONE) {
            fdt->entries[i] = (fd_entry_t){ .type = type, .flags = flags, .offset = 0 };
            return i;
        }
    }
    return -1;
}

void fd_free(fd_table_t *fdt, int fd) {
    if (fd < 0 || fd >= FD_MAX) return;
    fdt->entries[fd] = (fd_entry_t){ .type = FD_NONE };
}

fd_entry_t *fd_get(fd_table_t *fdt, int fd) {
    if (!fdt || fd < 0 || fd >= FD_MAX) return NULL;
    if (fdt->entries[fd].type == FD_NONE) return NULL;
    return &fdt->entries[fd];
}

fd_table_t *fd_table_copy(fd_table_t *src) {
    if (!src) return NULL;
    fd_table_t *dst = phys_to_virt((uint64_t)pmm_alloc());
    if (!dst) return NULL;
    for (int i = 0; i < FD_MAX; i++) dst->entries[i] = src->entries[i];
    return dst;
}
