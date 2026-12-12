/* linux/hw_random.h — hardware random number generators. */
#pragma once
#include <linux/types.h>
#include <linux/workqueue.h>
#include <linux/completion.h>
#include <linux/kref.h>

struct device;

struct hwrng {
    const char *name;
    int  (*init)(struct hwrng *rng);
    void (*cleanup)(struct hwrng *rng);
    int  (*data_present)(struct hwrng *rng, int wait);
    int  (*data_read)(struct hwrng *rng, u32 *data);
    int  (*read)(struct hwrng *rng, void *data, size_t maximum, bool wait);
    unsigned long priv;
    unsigned short quality;
    struct work_struct early_read_work;
};

int  hwrng_register(struct hwrng *rng);
void hwrng_unregister(struct hwrng *rng);
