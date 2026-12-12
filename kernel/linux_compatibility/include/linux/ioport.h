/* linux/ioport.h — hardware resources (BARs, port ranges). */
#pragma once
#include <linux/types.h>

#define IORESOURCE_BITS       0x000000ff
#define IORESOURCE_TYPE_BITS  0x00001f00
#define IORESOURCE_IO         0x00000100
#define IORESOURCE_MEM        0x00000200
#define IORESOURCE_REG        0x00000300
#define IORESOURCE_IRQ        0x00000400
#define IORESOURCE_DMA        0x00000800
#define IORESOURCE_PREFETCH   0x00002000
#define IORESOURCE_MEM_64     0x00100000
#define IORESOURCE_BUSY       0x80000000

struct resource {
    resource_size_t start;
    resource_size_t end;
    const char     *name;
    unsigned long   flags;
};

static inline resource_size_t resource_size(const struct resource *resource)
{
    return resource->end - resource->start + 1;
}

static inline unsigned long resource_type(const struct resource *resource)
{
    return resource->flags & IORESOURCE_TYPE_BITS;
}
