/* kernel/vfs/pstore/pstore.h — persistent storage of the panic log, shown in /sys/fs/pstore like Linux pstore (see docs/kernel/crash-capture.md). */
#pragma once
#include "vfs/vfs.h"

/* Before pmm_init: keeps the ramoops region (ramoops.mem_address / mem_size) away from the page allocator. */
void pstore_reserve_memory(void);
/* After sysfs: picks efi_pstore (UEFI variables) or ramoops (RAM kept over a warm reset) and lists their records. */
void pstore_initialize(vnode_t *sys_directory);
/* Panic path, other CPUs stopped: writes the newest console log through the backend (Linux pstore_dump). */
void pstore_dump_panic(void);
