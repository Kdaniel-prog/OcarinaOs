/* kernel/linux_compatibility/linux_compatibility.h — kernel entry point of the Linux driver compatibility layer. */
#pragma once

/* Binds built-in Linux drivers to delegated PCI devices; weak, because only the opt-in kernel links the shim. */
void linux_compatibility_initialize(void) __attribute__((weak));
