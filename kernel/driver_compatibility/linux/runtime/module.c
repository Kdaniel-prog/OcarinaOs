/* kernel/driver_compatibility/linux/runtime/module.c — starts the shim and runs the initcalls of the built-in Linux code by level. */
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/radix-tree.h>
#include <linux/moduleparam.h>
#include <linux/utsname.h>
#include <generated/uapi/linux/version.h>
#include <generated/utsrelease.h>
#include "driver_compatibility/linux/linux_compatibility.h"
#include "driver_compatibility/linux/internal.h"

#define INITCALL_LEVEL_COUNT 8

/* Level bounds come from upstream/linux.ld, with the names init/main.c uses. */
extern initcall_entry_t __initcall0_start[], __initcall1_start[], __initcall2_start[], __initcall3_start[],
                        __initcall4_start[], __initcall5_start[], __initcall6_start[], __initcall7_start[],
                        __initcall_end[];

/* Module parameters keep their compiled-in defaults: nothing parses a Linux kernel command line. */
const struct kernel_param_ops param_ops_bool;
const struct kernel_param_ops param_ops_int;
const struct kernel_param_ops param_ops_uint;
const struct kernel_param_ops param_ops_charp;
const struct kernel_param_ops param_ops_ulong;

/* init/main.c runs jump_label_init before any initcall; without CONFIG_JUMP_LABEL that only sets this. */
bool static_key_initialized = true;

struct uts_namespace init_uts_ns = {
    .name = { .sysname = "Linux", .nodename = "ocarina", .release = UTS_RELEASE, .machine = "x86_64" },
};

static initcall_entry_t *const initcall_levels[INITCALL_LEVEL_COUNT + 1] = {
    __initcall0_start, __initcall1_start, __initcall2_start, __initcall3_start,
    __initcall4_start, __initcall5_start, __initcall6_start, __initcall7_start, __initcall_end,
};

static void initcalls_run(void *argument)
{
    (void)argument;
    radix_tree_init();
    if (!linux_compatibility_workqueues_initialize() || !linux_compatibility_event_thread_start()) {
        printk(KERN_ERR "driver compatibility layer: out of memory, Linux drivers stay off\n");
        linux_compatibility_drivers_ready();
        return;
    }
    printk(KERN_INFO "self-test: %s\n", linux_compatibility_workqueue_self_test()
           ? "64 workqueues ran their work on 64 worker threads" : "FAILED: 64 workqueues");
    printk(KERN_INFO "self-test: %s\n", linux_compatibility_interrupt_self_test()
           ? "free_irq during an interrupt storm waited for the sleeping handler" : "FAILED: free_irq during an interrupt storm");
    printk(KERN_INFO "self-test: %s\n", linux_compatibility_page_self_test()
           ? "page pool, fragments and lazy vmemmap backing" : "FAILED: page pool, fragments or vmemmap backing");
    linux_compatibility_network_initialize();
    int delegated = linux_compatibility_pci_discover();
    printk(KERN_INFO "driver compatibility layer (Linux %d.%d API): %ld initcalls, %d delegated PCI devices\n",
           LINUX_VERSION_MAJOR, LINUX_VERSION_PATCHLEVEL, (long)(__initcall_end - __initcall0_start), delegated);
    for (int level = 0; level < INITCALL_LEVEL_COUNT; level++) {
        for (initcall_entry_t *call = initcall_levels[level]; call < initcall_levels[level + 1]; call++) {
            int error = (*call)();
            if (error)
                printk(KERN_WARNING "initcall %ps returned %d\n", *call, error);
        }
    }
    linux_compatibility_drivers_ready();
    printk(KERN_INFO "self-test: %s\n", linux_compatibility_graphics_address_self_test()
           ? "GEM lifetime, GPUVM ranges and execution locks" : "FAILED: GEM or GPUVM");
    printk(KERN_INFO "self-test: %s\n", linux_compatibility_graphics_memory_self_test()
           ? "TTM moved buffers through cached, write-combined, uncached and DMA-coherent pools, evicted and swapped them"
           : "FAILED: TTM moves, page pools, eviction or swap-out");
    printk(KERN_INFO "self-test: %s\n", linux_compatibility_graphics_self_test()
           ? "DRM range, buddy, DMA reservation and scheduler job" : "FAILED: DRM memory, DMA reservation or scheduler");
    printk(KERN_INFO "self-test: %s\n", linux_compatibility_i2c_bit_self_test()
           ? "i2c-algo-bit read a valid EDID over DDC from a simulated EEPROM" : "FAILED: i2c-algo-bit DDC read");
    printk(KERN_INFO "self-test: %s\n", linux_compatibility_backlight_self_test()
           ? "backlight class set and read a panel's brightness through /sys/class/backlight" : "FAILED: backlight class");
    printk(KERN_INFO "self-test: %s\n", linux_compatibility_switcheroo_self_test()
           ? "vga_switcheroo bound two GPUs and an audio function to a simulated ATPX/_DSM handler" : "FAILED: vga_switcheroo");
}

void linux_compatibility_initialize(void)
{
    linux_compatibility_processor_initialize();
    linux_compatibility_memory_initialize();
    if (!linux_compatibility_task_start(initcalls_run, NULL, "linux-init")) {
        printk(KERN_ERR "driver compatibility layer: cannot start the linux-init thread\n");
        linux_compatibility_drivers_ready();
    }
}
