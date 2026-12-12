/* linux/idr.h — integer identifier allocation (idr maps to pointers, ida only hands out numbers). */
#pragma once
#include <linux/xarray.h>

struct idr {
    struct xarray idr_rt;
    unsigned int  idr_next;
};

struct ida {
    struct xarray xa;
};

#define IDR_INIT(name)    { .idr_rt = XARRAY_INIT(name.idr_rt, XA_FLAGS_ALLOC), .idr_next = 0 }
#define DEFINE_IDR(name)  struct idr name = IDR_INIT(name)
#define IDA_INIT(name)    { .xa = XARRAY_INIT(name.xa, XA_FLAGS_ALLOC) }
#define DEFINE_IDA(name)  struct ida name = IDA_INIT(name)

void  idr_init(struct idr *idr);
int   idr_alloc(struct idr *idr, void *pointer, int start, int end, gfp_t flags);
int   idr_alloc_cyclic(struct idr *idr, void *pointer, int start, int end, gfp_t flags);
void *idr_find(struct idr *idr, unsigned long identifier);
void *idr_remove(struct idr *idr, unsigned long identifier);
void *idr_replace(struct idr *idr, void *pointer, unsigned long identifier);
void *idr_get_next(struct idr *idr, int *next_identifier);
void  idr_destroy(struct idr *idr);

#define idr_is_empty(idr)  xa_empty(&(idr)->idr_rt)
#define idr_preload(flags) do { (void)(flags); } while (0)
#define idr_preload_end()  do { } while (0)
#define idr_for_each_entry(idr, entry, identifier) \
    for (identifier = 0; ((entry) = idr_get_next(idr, &(identifier))) != NULL; identifier += 1U)

void ida_init(struct ida *ida);
int  ida_alloc_range(struct ida *ida, unsigned int minimum, unsigned int maximum, gfp_t flags);
void ida_free(struct ida *ida, unsigned int identifier);
void ida_destroy(struct ida *ida);

#define ida_alloc(ida, flags)              ida_alloc_range(ida, 0, ~0U, flags)
#define ida_alloc_min(ida, minimum, flags) ida_alloc_range(ida, minimum, ~0U, flags)
#define ida_alloc_max(ida, maximum, flags) ida_alloc_range(ida, 0, maximum, flags)
#define ida_is_empty(ida)                  xa_empty(&(ida)->xa)
