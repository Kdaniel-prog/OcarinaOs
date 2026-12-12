/* kernel/linux_compatibility/internal.h — functions shared between shim files (Linux-API side). */
#pragma once
#include <linux/types.h>
#include <linux/device.h>

void linux_compatibility_event_thread_start(void);
void linux_compatibility_event_thread_wake(void);
bool linux_compatibility_interrupts_registered(void);
void linux_compatibility_interrupts_poll(void);
void linux_compatibility_workqueues_initialize(void);
int  linux_compatibility_pci_discover(void);
bool linux_compatibility_driver_attach(struct device *dev, struct device_driver *driver);
const char *linux_compatibility_device_driver_name(const struct device *dev);
