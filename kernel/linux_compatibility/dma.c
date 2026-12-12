/* kernel/linux_compatibility/dma.c — coherent DMA memory and DMA masks (see docs/drivers/linux-driver-compatibility.md, "DMA"). */
#include <linux/dma-mapping.h>
#include <linux/string.h>
#include <linux/errno.h>
#include "kernel_bridge.h"

void *dma_alloc_attrs(struct device *dev, size_t size, dma_addr_t *dma_handle, gfp_t flags, unsigned long attributes)
{
    (void)flags;
    (void)attributes;
    unsigned long page_count = PAGE_ALIGN(size) >> PAGE_SHIFT;
    void *cpu_address = linux_compatibility_pages_allocate(page_count);
    if (!cpu_address)
        return NULL;
    dma_addr_t bus_address = virt_to_phys(cpu_address);
    if (dev && bus_address + size - 1 > dev->coherent_dma_mask) {
        dev_warn(dev, "coherent DMA buffer at %llx is above the device mask %llx\n", bus_address,
                 dev->coherent_dma_mask);
        linux_compatibility_pages_free(cpu_address, page_count);
        return NULL;
    }
    memset(cpu_address, 0, page_count << PAGE_SHIFT);
    *dma_handle = bus_address;
    return cpu_address;
}

void dma_free_attrs(struct device *dev, size_t size, void *cpu_address, dma_addr_t dma_handle,
                    unsigned long attributes)
{
    (void)dev;
    (void)dma_handle;
    (void)attributes;
    if (cpu_address)
        linux_compatibility_pages_free(cpu_address, PAGE_ALIGN(size) >> PAGE_SHIFT);
}

int dma_set_mask(struct device *dev, u64 mask)
{
    if (!dev->dma_mask || mask < DMA_BIT_MASK(32))
        return -EIO;
    *dev->dma_mask = mask;
    return 0;
}

int dma_set_coherent_mask(struct device *dev, u64 mask)
{
    if (mask < DMA_BIT_MASK(32))
        return -EIO;
    dev->coherent_dma_mask = mask;
    return 0;
}

/* Identity mapping: no IOMMU and no bounce buffers, so the bus address is the physical address. */
dma_addr_t dma_map_page_attrs(struct device *dev, struct page *page, size_t offset, size_t size,
                              enum dma_data_direction direction, unsigned long attributes)
{
    (void)direction;
    (void)attributes;
    dma_addr_t bus_address = page_to_phys(page) + offset;
    if (dev->dma_mask && bus_address + size - 1 > *dev->dma_mask)
        return DMA_MAPPING_ERROR;
    return bus_address;
}

void dma_unmap_page_attrs(struct device *dev, dma_addr_t address, size_t size, enum dma_data_direction direction,
                          unsigned long attributes)
{
    (void)dev;
    (void)address;
    (void)size;
    (void)direction;
    (void)attributes;
}

size_t dma_max_mapping_size(struct device *dev)
{
    (void)dev;
    return SIZE_MAX;
}
