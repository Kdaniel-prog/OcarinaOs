/* kernel/linux_compatibility/linux_compatibility.h — kernel entry point of the Linux driver compatibility layer. */
#pragma once

/* Binds built-in Linux drivers to delegated PCI devices; returns at once when no Linux driver is linked in. */
void linux_compatibility_initialize(void);
