/* kernel/driver_compatibility/linux/linux_compatibility.h — kernel entry point of the Linux driver compatibility layer. */
#pragma once

/* Binds built-in Linux drivers to delegated PCI devices; weak, because only the opt-in kernel links the shim. */
void linux_compatibility_initialize(void) __attribute__((weak));
/* Reserves the virtual range of Linux's struct page array before any page map is copied; the pages behind it are mapped on demand. */
void linux_compatibility_vmemmap_reserve(void);
/* Sleeps until the initcalls have probed the built-in drivers: as in Linux, init finds their device nodes. */
void linux_compatibility_wait_for_drivers(void);
