/* kernel/linux_compatibility/module.c — starts the shim and runs the initcalls of the built-in Linux drivers by level. */
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/sched.h>
#include "linux_compatibility.h"
#include "internal.h"

#define INITCALL_LEVEL_COUNT 8

/* Section bounds come from the linker; weak, so a kernel without Linux drivers still links. */
extern const struct linux_compatibility_initcall __start_linux_compatibility_initcalls[] __attribute__((weak));
extern const struct linux_compatibility_initcall __stop_linux_compatibility_initcalls[] __attribute__((weak));

static void initcalls_run(void *argument)
{
    (void)argument;
    for (int level = 0; level < INITCALL_LEVEL_COUNT; level++) {
        for (const struct linux_compatibility_initcall *call = __start_linux_compatibility_initcalls;
             call < __stop_linux_compatibility_initcalls; call++) {
            if (call->level != level)
                continue;
            int error = call->function();
            if (error)
                printk(KERN_WARNING "initcall %s returned %d\n", call->name, error);
        }
    }
}

void linux_compatibility_initialize(void)
{
    long initcall_count = __stop_linux_compatibility_initcalls - __start_linux_compatibility_initcalls;
    if (initcall_count == 0) {
        printk(KERN_INFO "driver compatibility layer: no Linux drivers built in\n");
        return;
    }
    linux_compatibility_workqueues_initialize();
    int delegated = linux_compatibility_pci_discover();
    linux_compatibility_event_thread_start();
    printk(KERN_INFO "driver compatibility layer (Linux 6.12 API): %ld initcalls, %d delegated PCI devices\n",
           initcall_count, delegated);
    linux_compatibility_task_start(initcalls_run, NULL, "linux-init");
}
