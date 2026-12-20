/* kernel/driver_compatibility/linux/user_access.h — copy_to_user into a syscall's kernel bounce buffer (see docs/drivers/bluetooth.md, "User memory"). */
#pragma once
#include <linux/types.h>

struct linux_compatibility_kernel_buffer {
    unsigned long start;
    unsigned long end;
    void         *previous;   /* the enclosing call's range, for nested driver calls */
};

/* Between enter and leave, user copies of the calling task may touch [start, start + length) of kernel memory. */
void linux_compatibility_kernel_buffer_enter(struct linux_compatibility_kernel_buffer *buffer, void *start, size_t length);
void linux_compatibility_kernel_buffer_leave(struct linux_compatibility_kernel_buffer *buffer);

/* TIF_SIGPENDING of current follows the calling thread's pending signals, so signal_pending() ends interruptible sleeps. */
void linux_compatibility_signal_refresh(void);
