/* kernel/core/panic.h — the one kernel panic path: stop the other CPUs, save the log to pstore, halt or reboot (see docs/crash-capture.md). */
#pragma once

/* Prints "Kernel panic - not syncing: <reason>"; reboots when the command line has panic=N (N<0 at once, N>0 after N seconds). */
void __attribute__((noreturn)) kernel_panic(const char *reason);
