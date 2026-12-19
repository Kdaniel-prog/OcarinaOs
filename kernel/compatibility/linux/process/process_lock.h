/* kernel/compatibility/linux/process/process_lock.h — the Linux process lock (see docs/kernel/scheduler.md, "Process lock"). */
#pragma once

struct linux_process;

/* Recursive sleeping mutex; nothing under it copies user memory or takes the address-space, network, VFS or volume locks. */
void process_lock_acquire(void);
void process_lock_release(void);
/* Under the lock: process lost its last reference; the outermost release destroys it after unlocking. */
void process_lock_defer_destroy(struct linux_process *process);
