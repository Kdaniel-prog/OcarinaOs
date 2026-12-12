/* kernel/linux_compatibility/idr.c — xarray as a sorted (index, entry) array, with idr and ida on top. */
#include <linux/kernel.h>
#include <linux/idr.h>
#include <linux/xarray.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/errno.h>

#define XARRAY_INITIAL_CAPACITY 8

void xa_init_flags(struct xarray *array, unsigned int flags)
{
    spin_lock_init(&array->xa_lock);
    array->xa_flags = flags;
    array->count = 0;
    array->capacity = 0;
    array->slots = NULL;
}

static unsigned long slot_position(const struct xarray *array, unsigned long index)
{
    unsigned long low = 0, high = array->count;
    while (low < high) {
        unsigned long middle = (low + high) / 2;
        if (array->slots[middle].index < index)
            low = middle + 1;
        else
            high = middle;
    }
    return low;
}

static bool slot_matches(const struct xarray *array, unsigned long position, unsigned long index)
{
    return position < array->count && array->slots[position].index == index;
}

static int slots_reserve(struct xarray *array, gfp_t flags)
{
    if (array->count < array->capacity)
        return 0;
    unsigned long capacity = array->capacity ? array->capacity * 2 : XARRAY_INITIAL_CAPACITY;
    struct xarray_slot *slots = krealloc_array(array->slots, capacity, sizeof(*slots), flags);
    if (!slots)
        return -ENOMEM;
    array->slots = slots;
    array->capacity = capacity;
    return 0;
}

static int slot_insert(struct xarray *array, unsigned long position, unsigned long index, void *entry, gfp_t flags)
{
    int error = slots_reserve(array, flags);
    if (error)
        return error;
    memmove(&array->slots[position + 1], &array->slots[position],
            (array->count - position) * sizeof(*array->slots));
    array->slots[position].index = index;
    array->slots[position].entry = entry;
    array->count++;
    return 0;
}

static void *slot_remove(struct xarray *array, unsigned long position)
{
    void *entry = array->slots[position].entry;
    array->count--;
    memmove(&array->slots[position], &array->slots[position + 1],
            (array->count - position) * sizeof(*array->slots));
    return entry;
}

void *xa_load(struct xarray *array, unsigned long index)
{
    unsigned long flags;
    spin_lock_irqsave(&array->xa_lock, flags);
    unsigned long position = slot_position(array, index);
    void *entry = slot_matches(array, position, index) ? array->slots[position].entry : NULL;
    spin_unlock_irqrestore(&array->xa_lock, flags);
    return entry;
}

void *xa_store(struct xarray *array, unsigned long index, void *entry, gfp_t gfp)
{
    unsigned long flags;
    void *old = NULL;
    spin_lock_irqsave(&array->xa_lock, flags);
    unsigned long position = slot_position(array, index);
    if (slot_matches(array, position, index)) {
        old = entry ? array->slots[position].entry : slot_remove(array, position);
        if (entry)
            array->slots[position].entry = entry;
    } else if (entry) {
        int error = slot_insert(array, position, index, entry, gfp);
        if (error)
            old = ERR_PTR(error);
    }
    spin_unlock_irqrestore(&array->xa_lock, flags);
    return old;
}

int xa_insert(struct xarray *array, unsigned long index, void *entry, gfp_t gfp)
{
    unsigned long flags;
    int error;
    spin_lock_irqsave(&array->xa_lock, flags);
    unsigned long position = slot_position(array, index);
    error = slot_matches(array, position, index) ? -EBUSY : slot_insert(array, position, index, entry, gfp);
    spin_unlock_irqrestore(&array->xa_lock, flags);
    return error;
}

void *xa_erase(struct xarray *array, unsigned long index)
{
    return xa_store(array, index, NULL, 0);
}

int xa_alloc(struct xarray *array, u32 *identifier, void *entry, struct xa_limit limit, gfp_t gfp)
{
    unsigned long flags;
    int error = -EBUSY;
    unsigned long candidate = limit.min;
    if ((array->xa_flags & XA_FLAGS_ALLOC1) == XA_FLAGS_ALLOC1 && candidate == 0)
        candidate = 1;
    spin_lock_irqsave(&array->xa_lock, flags);
    unsigned long position = slot_position(array, candidate);
    while (slot_matches(array, position, candidate)) {
        candidate++;
        position++;
    }
    if (candidate <= limit.max) {
        error = slot_insert(array, position, candidate, entry, gfp);
        if (!error)
            *identifier = (u32)candidate;
    }
    spin_unlock_irqrestore(&array->xa_lock, flags);
    return error;
}

void *xa_find(struct xarray *array, unsigned long *index, unsigned long maximum, unsigned int filter)
{
    (void)filter;
    unsigned long flags;
    void *entry = NULL;
    spin_lock_irqsave(&array->xa_lock, flags);
    unsigned long position = slot_position(array, *index);
    if (position < array->count && array->slots[position].index <= maximum) {
        *index = array->slots[position].index;
        entry = array->slots[position].entry;
    }
    spin_unlock_irqrestore(&array->xa_lock, flags);
    return entry;
}

void *xa_find_after(struct xarray *array, unsigned long *index, unsigned long maximum, unsigned int filter)
{
    if (*index == ULONG_MAX)
        return NULL;
    unsigned long next = *index + 1;
    void *entry = xa_find(array, &next, maximum, filter);
    if (entry)
        *index = next;
    return entry;
}

void xa_destroy(struct xarray *array)
{
    kfree(array->slots);
    array->slots = NULL;
    array->count = 0;
    array->capacity = 0;
}

void idr_init(struct idr *idr)
{
    xa_init_flags(&idr->idr_rt, XA_FLAGS_ALLOC);
    idr->idr_next = 0;
}

int idr_alloc(struct idr *idr, void *pointer, int start, int end, gfp_t flags)
{
    u32 identifier;
    struct xa_limit limit = XA_LIMIT((u32)start, end > 0 ? (u32)end - 1 : (u32)INT_MAX);
    int error = xa_alloc(&idr->idr_rt, &identifier, pointer ? pointer : XA_PRESENT, limit, flags);
    if (error)
        return error == -EBUSY ? -ENOSPC : error;
    return (int)identifier;
}

int idr_alloc_cyclic(struct idr *idr, void *pointer, int start, int end, gfp_t flags)
{
    int first = max_t(int, start, (int)idr->idr_next);
    int identifier = idr_alloc(idr, pointer, first, end, flags);
    if (identifier == -ENOSPC && first > start)
        identifier = idr_alloc(idr, pointer, start, end, flags);
    if (identifier >= 0)
        idr->idr_next = (unsigned int)identifier + 1;
    return identifier;
}

void *idr_find(struct idr *idr, unsigned long identifier)
{
    void *entry = xa_load(&idr->idr_rt, identifier);
    return entry == XA_PRESENT ? NULL : entry;
}

void *idr_remove(struct idr *idr, unsigned long identifier)
{
    void *entry = xa_erase(&idr->idr_rt, identifier);
    return entry == XA_PRESENT ? NULL : entry;
}

void *idr_replace(struct idr *idr, void *pointer, unsigned long identifier)
{
    if (!xa_load(&idr->idr_rt, identifier))
        return ERR_PTR(-ENOENT);
    void *old = xa_store(&idr->idr_rt, identifier, pointer ? pointer : XA_PRESENT, GFP_KERNEL);
    return old == XA_PRESENT ? NULL : old;
}

void *idr_get_next(struct idr *idr, int *next_identifier)
{
    unsigned long index = (unsigned long)*next_identifier;
    void *entry;
    while ((entry = xa_find(&idr->idr_rt, &index, INT_MAX, 0)) == XA_PRESENT)
        index++;
    if (entry)
        *next_identifier = (int)index;
    return entry;
}

void idr_destroy(struct idr *idr)
{
    xa_destroy(&idr->idr_rt);
}

void ida_init(struct ida *ida)
{
    xa_init_flags(&ida->xa, XA_FLAGS_ALLOC);
}

int ida_alloc_range(struct ida *ida, unsigned int minimum, unsigned int maximum, gfp_t flags)
{
    u32 identifier;
    int error = xa_alloc(&ida->xa, &identifier, XA_PRESENT, XA_LIMIT(minimum, min_t(unsigned int, maximum, INT_MAX)),
                         flags);
    if (error)
        return error == -EBUSY ? -ENOSPC : error;
    return (int)identifier;
}

void ida_free(struct ida *ida, unsigned int identifier)
{
    xa_erase(&ida->xa, identifier);
}

void ida_destroy(struct ida *ida)
{
    xa_destroy(&ida->xa);
}
