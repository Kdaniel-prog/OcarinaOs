/* kernel/core/kernel_services.h — kernel threads and the deferred-work service thread (see docs/drivers/platform.md, "Kernel services thread"). */
#pragma once
#include <stdint.h>

#define KERNEL_SERVICE_IO_NOTIFY  (1u << 0)   /* wake the wait queues interrupt handlers deferred (linux_wait_queue_wake_deferred) */
#define KERNEL_SERVICE_WAYLAND    (1u << 1)   /* a Unix socket or input changed: let the in-kernel Wayland server look */
#define KERNEL_SERVICE_SOUND      (1u << 2)   /* a sound card interrupt: update PCM pointers, then wake pollers */
#define KERNEL_SERVICE_REAP       (1u << 3)   /* free threads that exited and have left every CPU */
#define KERNEL_SERVICE_THERMAL    (1u << 4)   /* a thermal zone's _TZP or passive sampling period ran out */
#define KERNEL_SERVICE_LOG_SCREEN (1u << 5)   /* new kernel log records for the recovery screen */
#define KERNEL_SERVICE_CGROUP     (1u << 6)   /* the last page of a removed memory cgroup was freed: let it go */

struct thread;

/* Starts entry as a kernel thread in its own kernel-personality process; NULL when out of memory. */
struct thread *kernel_thread_start(void (*entry)(void));

void kernel_services_start(void);
/* Interrupt-safe: records the requested services and wakes the service thread. */
void kernel_services_request(uint32_t services);
