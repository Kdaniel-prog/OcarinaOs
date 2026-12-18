/* kernel/driver_compatibility/linux/runtime/hw_random.c — hardware RNG registration; like Linux's hwrng core it feeds early randomness to the kernel pool. */
#include <linux/hw_random.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <linux/errno.h>
#include "driver_compatibility/linux/kernel_bridge.h"

#define EARLY_RANDOMNESS_BYTES 16

/* struct hwrng has no room for our work item, so each registration gets a record. */
struct hwrng_registration {
    struct hwrng      *rng;
    struct work_struct early_read_work;
    struct list_head   entry;
};

static LIST_HEAD(registrations);

/* The buffer is kmalloc'd, so it is aligned for data_read's u32 and at least that large (like Linux rng_get_data). */
static int hwrng_read_bytes(struct hwrng *rng, u8 *buffer, size_t size)
{
    if (rng->read)
        return rng->read(rng, buffer, size, true);
    return rng->data_read(rng, (u32 *)buffer);
}

static void hwrng_early_read(struct work_struct *work)
{
    struct hwrng *rng = container_of(work, struct hwrng_registration, early_read_work)->rng;
    // A driver may DMA into it and kernel stacks are outside the direct map, so no stack buffer (like Linux add_early_randomness).
    u8 *bytes = kmalloc(EARLY_RANDOMNESS_BYTES, GFP_KERNEL);
    char text[EARLY_RANDOMNESS_BYTES * 2 + 1];
    if (!bytes)
        return;
    int count = hwrng_read_bytes(rng, bytes, EARLY_RANDOMNESS_BYTES);
    if (count < 0) {
        printk(KERN_ERR "hwrng %s: early read failed with error %d\n", rng->name, count);
        kfree(bytes);
        return;
    }
    count = min(count, EARLY_RANDOMNESS_BYTES);
    linux_compatibility_random_add_hardware(bytes, (unsigned long)count);
    for (int index = 0; index < count; index++)
        snprintf(&text[index * 2], 3, "%02x", bytes[index]);
    text[count * 2] = '\0';
    kfree(bytes);
    printk(KERN_INFO "hwrng %s: registered, read %d random bytes: %s\n", rng->name, count, text);
}

int hwrng_register(struct hwrng *rng)
{
    if (!rng->name || (!rng->read && !rng->data_read))
        return -EINVAL;
    struct hwrng_registration *registration = kzalloc(sizeof(*registration), GFP_KERNEL);
    if (!registration)
        return -ENOMEM;
    if (rng->init) {
        int error = rng->init(rng);
        if (error) {
            kfree(registration);
            return error;
        }
    }
    registration->rng = rng;
    INIT_WORK(&registration->early_read_work, hwrng_early_read);
    list_add_tail(&registration->entry, &registrations);
    schedule_work(&registration->early_read_work);
    return 0;
}

void hwrng_unregister(struct hwrng *rng)
{
    struct hwrng_registration *registration;
    list_for_each_entry(registration, &registrations, entry) {
        if (registration->rng != rng)
            continue;
        list_del(&registration->entry);
        cancel_work_sync(&registration->early_read_work);
        if (rng->cleanup)
            rng->cleanup(rng);
        kfree(registration);
        return;
    }
}
