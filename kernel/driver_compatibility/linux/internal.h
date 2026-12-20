/* kernel/driver_compatibility/linux/internal.h — functions shared between shim files (Linux-API side). */
#pragma once
#include <linux/types.h>
#include <linux/device.h>
#include <linux/sched.h>
#include "driver_compatibility/linux/kernel_bridge.h"

struct pci_dev;

void linux_compatibility_memory_initialize(void);
void linux_compatibility_processor_initialize(void);
struct task_struct *linux_compatibility_task_start(void (*entry)(void *argument), void *argument, const char *name);
void                linux_compatibility_task_exit(void) __attribute__((noreturn));
void linux_compatibility_task_main(void *argument);
/* Sets "current" to the calling thread's task; call on every entry into Linux code and after bridge calls that sleep. */
struct task_struct *linux_compatibility_current_refresh(void);
/* Brackets a call from OcarinaOs into Linux code; a thread without a task gets one until the matching leave. NULL when out of memory. */
struct task_struct *linux_compatibility_call_enter(void);
/* As linux_compatibility_call_enter, but NULL at once when another thread holds the Linux lock (memory reclaim). */
struct task_struct *linux_compatibility_call_try_enter(void);
void linux_compatibility_call_leave(struct task_struct *task);
/* set_current_state with a real memory barrier, for sleepers that check a condition another CPU sets. */
void linux_compatibility_set_current_state(unsigned int state);
bool linux_compatibility_event_thread_start(void);
void linux_compatibility_event_thread_wake(void);
bool linux_compatibility_rcu_callbacks_pending(void);
void linux_compatibility_rcu_callbacks_run(void);
void linux_compatibility_hrtimers_run(void);
/* Monotonic nanoseconds of the earliest hrtimer, 0 when none is queued. */
u64  linux_compatibility_hrtimers_next_deadline(void);
/* schedule_timeout to a monotonic nanosecond deadline, so hrtimers wake their thread on time, not on the next tick. */
void linux_compatibility_schedule_until(u64 deadline);
bool linux_compatibility_tasklets_pending(void);
void linux_compatibility_tasklets_run(void);
bool linux_compatibility_napi_pending(void);
void linux_compatibility_napi_run(void);
void linux_compatibility_network_initialize(void);
int  linux_compatibility_pci_device_index(const struct pci_dev *pdev);
unsigned int linux_compatibility_pci_intx_irq(int index);
/* Which INTx line or message vector a Linux interrupt number names; false when none. */
bool linux_compatibility_pci_interrupt_source(unsigned int irq, linux_compatibility_interrupt_source_t *source);
bool linux_compatibility_workqueues_initialize(void);
/* Boot self-tests (docs/drivers/linux-driver-compatibility.md, "Self-tests"); true when they pass. */
bool linux_compatibility_workqueue_self_test(void);
bool linux_compatibility_interrupt_self_test(void);
bool linux_compatibility_i2c_bit_self_test(void);
bool linux_compatibility_backlight_self_test(void);
bool linux_compatibility_switcheroo_self_test(void);
bool linux_compatibility_graphics_self_test(void);
bool linux_compatibility_graphics_memory_self_test(void);
bool linux_compatibility_graphics_address_self_test(void);
bool linux_compatibility_page_self_test(void);
bool linux_compatibility_page_pool_self_test(void);
int  linux_compatibility_pci_discover(void);
bool linux_compatibility_driver_attach(struct device *device, struct device_driver *driver);
/* The visible attributes of the device's unnamed groups (class, type, own) in a kcalloc'd array; NULL and *count 0 for none. */
linux_compatibility_attribute_t *linux_compatibility_device_attributes_collect(struct device *dev, unsigned int *count);
/* A fresh inode with its page cache (address_space), one reference. */
struct inode *linux_compatibility_inode_create(struct super_block *super);
/* A bridge read's kernel buffer: copy_to_user writes it directly while it is set (NULL clears it). */
