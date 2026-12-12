/* linux/xarray.h — index-to-pointer maps, kept as a sorted array (see docs/drivers/linux-driver-compatibility.md). */
#pragma once
#include <linux/types.h>
#include <linux/spinlock.h>
#include <linux/gfp_types.h>
#include <linux/limits.h>
#include <linux/err.h>

#define XA_FLAGS_ALLOC   0x1u
#define XA_FLAGS_ALLOC1  0x3u
#define XA_PRESENT       ((void *)1)

struct xarray_slot {
    unsigned long index;
    void         *entry;
};

struct xarray {
    spinlock_t          xa_lock;
    unsigned int        xa_flags;
    unsigned long       count;
    unsigned long       capacity;
    struct xarray_slot *slots;
};

struct xa_limit {
    u32 max;
    u32 min;
};

#define XA_LIMIT(minimum, maximum) ((struct xa_limit){ .min = (minimum), .max = (maximum) })
#define xa_limit_32b XA_LIMIT(0, UINT_MAX)
#define xa_limit_31b XA_LIMIT(0, INT_MAX)
#define xa_limit_16b XA_LIMIT(0, USHRT_MAX)

#define XARRAY_INIT(name, flags) { .xa_lock = __SPIN_LOCK_UNLOCKED(name.xa_lock), .xa_flags = (flags), \
    .count = 0, .capacity = 0, .slots = NULL }
#define DEFINE_XARRAY_FLAGS(name, flags) struct xarray name = XARRAY_INIT(name, flags)
#define DEFINE_XARRAY(name)        DEFINE_XARRAY_FLAGS(name, 0)
#define DEFINE_XARRAY_ALLOC(name)  DEFINE_XARRAY_FLAGS(name, XA_FLAGS_ALLOC)
#define DEFINE_XARRAY_ALLOC1(name) DEFINE_XARRAY_FLAGS(name, XA_FLAGS_ALLOC1)

void  xa_init_flags(struct xarray *array, unsigned int flags);
void *xa_load(struct xarray *array, unsigned long index);
void *xa_store(struct xarray *array, unsigned long index, void *entry, gfp_t flags);
int   xa_insert(struct xarray *array, unsigned long index, void *entry, gfp_t flags);
void *xa_erase(struct xarray *array, unsigned long index);
int   xa_alloc(struct xarray *array, u32 *identifier, void *entry, struct xa_limit limit, gfp_t flags);
void *xa_find(struct xarray *array, unsigned long *index, unsigned long maximum, unsigned int filter);
void *xa_find_after(struct xarray *array, unsigned long *index, unsigned long maximum, unsigned int filter);
void  xa_destroy(struct xarray *array);

#define xa_init(array)           xa_init_flags(array, 0)
#define xa_empty(array)          ((array)->count == 0)
#define xa_err(entry)            (IS_ERR(entry) ? (int)PTR_ERR(entry) : 0)
#define xa_is_err(entry)         IS_ERR(entry)
#define xa_lock(array)           spin_lock(&(array)->xa_lock)
#define xa_unlock(array)         spin_unlock(&(array)->xa_lock)
#define xa_for_each(array, index, entry) \
    for (index = 0, entry = xa_find(array, &index, ULONG_MAX, 0); entry; \
         entry = xa_find_after(array, &index, ULONG_MAX, 0))
