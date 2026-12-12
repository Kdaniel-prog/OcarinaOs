/* kernel/linux_compatibility/internal.h — functions shared between shim files (Linux-API side). */
#pragma once
#include <linux/types.h>
#include <linux/device.h>
#include <linux/sched.h>

void linux_compatibility_memory_initialize(void);
struct task_struct *linux_compatibility_task_start(void (*entry)(void *argument), void *argument, const char *name);
void linux_compatibility_event_thread_start(void);
void linux_compatibility_event_thread_wake(void);
bool linux_compatibility_rcu_callbacks_pending(void);
void linux_compatibility_rcu_callbacks_run(void);
void linux_compatibility_hrtimers_run(void);
unsigned long linux_compatibility_hrtimers_next_tick(void);
bool linux_compatibility_tasklets_pending(void);
void linux_compatibility_tasklets_run(void);
void linux_compatibility_network_initialize(void);
struct net_device *linux_compatibility_netdev_find(const char *name);
bool linux_compatibility_interrupts_registered(void);
void linux_compatibility_interrupts_poll(void);
void linux_compatibility_workqueues_initialize(void);
int  linux_compatibility_pci_discover(void);
bool linux_compatibility_driver_attach(struct device *device, struct device_driver *driver);
