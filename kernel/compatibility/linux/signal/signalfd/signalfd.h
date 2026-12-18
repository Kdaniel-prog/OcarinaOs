#pragma once
#include "compatibility/linux/process/task.h"

/* signalfd(2) (signalfd.c, docs/kernel/linux-abi.md "Signals"): wakes the signalfds that process last read or polled. */
void signalfd_notify(linux_process_t *process, int signal);
/* The process is freed: signalfds still open elsewhere forget it. */
void signalfd_process_released(linux_process_t *process);
void linux_register_signalfd_syscalls(syscall_fn_t *table);
