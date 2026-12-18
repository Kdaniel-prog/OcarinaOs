/* kernel/driver_compatibility/linux/system_call/call.h — runs one bridge entry point as a Linux task, so "current" is valid inside Linux code (see docs/drivers/bluetooth.md). */
#pragma once
#include "driver_compatibility/linux/internal.h"

/* The expression's value, or failure_value when the calling thread cannot get a task. */
#define LINUX_COMPATIBILITY_CALL(expression, failure_value) ({                        \
    struct task_struct *call_task = linux_compatibility_call_enter();                  \
    typeof(expression) call_result = call_task ? (expression) : (failure_value);       \
    if (call_task)                                                                     \
        linux_compatibility_call_leave(call_task);                                     \
    call_result;                                                                       \
})
