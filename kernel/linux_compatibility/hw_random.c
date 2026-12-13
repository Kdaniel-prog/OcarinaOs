/* kernel/linux_compatibility/hw_random.c — hardware RNG registration; like Linux's hwrng core it feeds early randomness to the kernel pool. */
#include <linux/hw_random.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#include <linux/errno.h>
#include "kernel_bridge.h"

#define EARLY_RANDOMNESS_BYTES 16

/* struct hwrng has no room for our work item, so each registration gets a record. */
struct hwrng_registration {
    struct hwrng      *rng;
    struct work_struct early_read_work;
    struct list_head   entry;
};

static LIST_HEAD(registrations);

static int hwrng_read_bytes(struct hwrng *rng, u8 *buffer, size_t size)
{
    if (rng->read)
        return rng->read(rng, buffer, size, true);
    u32 word;
    int count = rng->data_read(rng, &word);
    if (count > 0)
        memcpy(buffer, &word, min_t(size_t, (size_t)count, size));
    return count;
}

static void hwrng_early_read(struct work_struct *work)
{
    struct hwrng *rng = container_of(work, struct hwrng_registration, early_read_work)->rng;
    u8 bytes[EARLY_RANDOMNESS_BYTES];
    char text[EARLY_RANDOMNESS_BYTES * 2 + 1];
    int count = hwrng_read_bytes(rng, bytes, sizeof(bytes));
    if (count < 0) {
        printk(KERN_ERR "hwrng %s: early read failed with error %d\n", rng->name, count);
        return;
    }
    count = min(count, EARLY_RANDOMNESS_BYTES);
    linux_compatibility_random_add_hardware(bytes, (unsigned long)count);
    for (int index = 0; index < count; index++)
        snprintf(&text[index * 2], 3, "%02x", bytes[index]);
    text[count * 2] = '\0';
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
