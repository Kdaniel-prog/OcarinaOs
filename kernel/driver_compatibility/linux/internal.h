/* kernel/driver_compatibility/linux/internal.h — functions shared between shim files (Linux-API side). */
#pragma once
#include <linux/types.h>
#include <linux/device.h>
#include <linux/sched.h>

void linux_compatibility_memory_initialize(void);
struct task_struct *linux_compatibility_task_start(void (*entry)(void *argument), void *argument, const char *name);
void                linux_compatibility_task_exit(void) __attribute__((noreturn));
/* The workqueue a worker task serves (NULL for other tasks). */
void              **linux_compatibility_task_workqueue(struct task_struct *task);
void linux_compatibility_task_main(void *argument);
/* Sets "current" to the calling thread's task; call on every entry into Linux code and after bridge calls that sleep. */
struct task_struct *linux_compatibility_current_refresh(void);
/* Brackets a call from OcarinaOs into Linux code; a thread without a task gets one until the matching leave. NULL when out of memory. */
struct task_struct *linux_compatibility_call_enter(void);
void linux_compatibility_call_leave(struct task_struct *task);
/* set_current_state with a real memory barrier, for sleepers that check a condition another CPU sets. */
void linux_compatibility_set_current_state(unsigned int state);
bool linux_compatibility_event_thread_start(void);
void linux_compatibility_event_thread_wake(void);
bool linux_compatibility_rcu_callbacks_pending(void);
void linux_compatibility_rcu_callbacks_run(void);
void linux_compatibility_hrtimers_run(void);
unsigned long linux_compatibility_hrtimers_next_tick(void);
bool linux_compatibility_tasklets_pending(void);
void linux_compatibility_tasklets_run(void);
bool linux_compatibility_napi_pending(void);
void linux_compatibility_napi_run(void);
void linux_compatibility_network_initialize(void);
int  linux_compatibility_pci_index_of_irq(unsigned int irq);
bool linux_compatibility_workqueues_initialize(void);
/* Boot self-tests (docs/drivers/linux-driver-compatibility.md, "Self-tests"); true when they pass. */
bool linux_compatibility_workqueue_self_test(void);
bool linux_compatibility_interrupt_self_test(void);
bool linux_compatibility_graphics_self_test(void);
bool linux_compatibility_graphics_memory_self_test(void);
bool linux_compatibility_graphics_address_self_test(void);
bool linux_compatibility_page_self_test(void);
bool linux_compatibility_page_pool_self_test(void);
int  linux_compatibility_pci_discover(void);
bool linux_compatibility_driver_attach(struct device *device, struct device_driver *driver);
