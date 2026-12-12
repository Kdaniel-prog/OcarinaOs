/* kernel/linux_compatibility/hw_random.c — hardware RNG registration; like Linux's hwrng core it reads early randomness at once. */
#include <linux/hw_random.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/errno.h>

#define EARLY_RANDOMNESS_BYTES 16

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
    struct hwrng *rng = container_of(work, struct hwrng, early_read_work);
    u8 bytes[EARLY_RANDOMNESS_BYTES];
    char text[EARLY_RANDOMNESS_BYTES * 2 + 1];
    int count = hwrng_read_bytes(rng, bytes, sizeof(bytes));
    if (count < 0) {
        printk(KERN_ERR "hwrng %s: early read failed with error %d\n", rng->name, count);
        return;
    }
    for (int index = 0; index < count && index < EARLY_RANDOMNESS_BYTES; index++)
        snprintf(&text[index * 2], 3, "%02x", bytes[index]);
    text[min(count, EARLY_RANDOMNESS_BYTES) * 2] = '\0';
    printk(KERN_INFO "hwrng %s: registered, read %d random bytes: %s\n", rng->name, count, text);
}

int hwrng_register(struct hwrng *rng)
{
    if (!rng->name || (!rng->read && !rng->data_read))
        return -EINVAL;
    if (rng->init) {
        int error = rng->init(rng);
        if (error)
            return error;
    }
    INIT_WORK(&rng->early_read_work, hwrng_early_read);
    schedule_work(&rng->early_read_work);
    return 0;
}

void hwrng_unregister(struct hwrng *rng)
{
    cancel_work_sync(&rng->early_read_work);
    if (rng->cleanup)
        rng->cleanup(rng);
}
