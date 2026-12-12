/* kernel/linux_compatibility/module.c — starts the shim and runs the initcalls of the built-in Linux code by level. */
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/radix-tree.h>
#include <generated/uapi/linux/version.h>
#include "linux_compatibility.h"
#include "internal.h"

#define INITCALL_LEVEL_COUNT 8

/* Level bounds come from upstream/linux.ld, with the names init/main.c uses. */
extern initcall_entry_t __initcall0_start[], __initcall1_start[], __initcall2_start[], __initcall3_start[],
                        __initcall4_start[], __initcall5_start[], __initcall6_start[], __initcall7_start[],
                        __initcall_end[];

static initcall_entry_t *const initcall_levels[INITCALL_LEVEL_COUNT + 1] = {
    __initcall0_start, __initcall1_start, __initcall2_start, __initcall3_start,
    __initcall4_start, __initcall5_start, __initcall6_start, __initcall7_start, __initcall_end,
};

static void initcalls_run(void *argument)
{
    (void)argument;
    radix_tree_init();
    linux_compatibility_workqueues_initialize();
    int delegated = linux_compatibility_pci_discover();
    linux_compatibility_event_thread_start();
    printk(KERN_INFO "driver compatibility layer (Linux %d.%d API): %ld initcalls, %d delegated PCI devices\n",
           LINUX_VERSION_MAJOR, LINUX_VERSION_PATCHLEVEL, (long)(__initcall_end - __initcall0_start), delegated);
    for (int level = 0; level < INITCALL_LEVEL_COUNT; level++) {
        for (initcall_entry_t *call = initcall_levels[level]; call < initcall_levels[level + 1]; call++) {
            int error = (*call)();
            if (error)
                printk(KERN_WARNING "initcall %ps returned %d\n", *call, error);
        }
    }
}

void linux_compatibility_initialize(void)
{
    linux_compatibility_memory_initialize();
    if (!linux_compatibility_task_start(initcalls_run, NULL, "linux-init"))
        printk(KERN_ERR "driver compatibility layer: cannot start the linux-init thread\n");
}
