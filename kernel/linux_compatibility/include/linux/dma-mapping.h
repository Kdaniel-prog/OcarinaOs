/* linux/dma-mapping.h — DMA API over OcarinaOs pages; x86 is cache-coherent and has no IOMMU in use yet. */
#pragma once
#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/dma-direction.h>
#include <linux/scatterlist.h>
#include <linux/mm.h>

#define DMA_BIT_MASK(bits)       (((bits) == 64) ? ~0ULL : ((1ULL << (bits)) - 1))
#define DMA_MAPPING_ERROR        (~(dma_addr_t)0)
#define DMA_ATTR_WEAK_ORDERING   (1UL << 1)
#define DMA_ATTR_WRITE_COMBINE   (1UL << 2)
#define DMA_ATTR_NO_KERNEL_MAPPING (1UL << 4)
#define DMA_ATTR_SKIP_CPU_SYNC   (1UL << 5)
#define DMA_ATTR_NO_WARN         (1UL << 8)

void *dma_alloc_attrs(struct device *dev, size_t size, dma_addr_t *dma_handle, gfp_t flags, unsigned long attributes);
void  dma_free_attrs(struct device *dev, size_t size, void *cpu_address, dma_addr_t dma_handle,
                     unsigned long attributes);
int   dma_set_mask(struct device *dev, u64 mask);
int   dma_set_coherent_mask(struct device *dev, u64 mask);

static inline void *dma_alloc_coherent(struct device *dev, size_t size, dma_addr_t *dma_handle, gfp_t flags)
{
    return dma_alloc_attrs(dev, size, dma_handle, flags, 0);
}

static inline void dma_free_coherent(struct device *dev, size_t size, void *cpu_address, dma_addr_t dma_handle)
{
    dma_free_attrs(dev, size, cpu_address, dma_handle, 0);
}

static inline int dma_set_mask_and_coherent(struct device *dev, u64 mask)
{
    int error = dma_set_mask(dev, mask);
    return error ? error : dma_set_coherent_mask(dev, mask);
}

static inline dma_addr_t dma_map_page_attrs(struct device *dev, struct page *page, size_t offset, size_t size,
                                            enum dma_data_direction direction, unsigned long attributes)
{
    (void)dev;
    (void)size;
    (void)direction;
    (void)attributes;
    return page_to_phys(page) + offset;
}

static inline dma_addr_t dma_map_single_attrs(struct device *dev, void *cpu_address, size_t size,
                                              enum dma_data_direction direction, unsigned long attributes)
{
    return dma_map_page_attrs(dev, virt_to_page(cpu_address), offset_in_page(cpu_address), size, direction,
                              attributes);
}

static inline void dma_unmap_page_attrs(struct device *dev, dma_addr_t address, size_t size,
                                        enum dma_data_direction direction, unsigned long attributes)
{
    (void)dev;
    (void)address;
    (void)size;
    (void)direction;
    (void)attributes;
}

static inline int dma_map_sg_attrs(struct device *dev, struct scatterlist *list, int count,
                                   enum dma_data_direction direction, unsigned long attributes)
{
    struct scatterlist *sg;
    int index;
    for_each_sg(list, sg, count, index) {
        sg->dma_address = dma_map_page_attrs(dev, sg_page(sg), sg->offset, sg->length, direction, attributes);
        sg->dma_length = sg->length;
    }
    return count;
}

static inline int dma_mapping_error(struct device *dev, dma_addr_t address)
{
    (void)dev;
    return address == DMA_MAPPING_ERROR;
}

static inline void dma_sync_single_for_cpu(struct device *dev, dma_addr_t address, size_t size,
                                           enum dma_data_direction direction)
{
    (void)dev;
    (void)address;
    (void)size;
    (void)direction;
    barrier();
}

static inline size_t dma_max_mapping_size(struct device *dev)
{
    (void)dev;
    return SIZE_MAX;
}

static inline bool dma_need_sync(struct device *dev, dma_addr_t address)
{
    (void)dev;
    (void)address;
    return false;
}

static inline u64 dma_get_mask(struct device *dev)
{
    return dev->dma_mask ? *dev->dma_mask : DMA_BIT_MASK(32);
}

#define dma_map_page(dev, page, offset, size, direction) dma_map_page_attrs(dev, page, offset, size, direction, 0)
#define dma_unmap_page(dev, address, size, direction)    dma_unmap_page_attrs(dev, address, size, direction, 0)
#define dma_map_single(dev, cpu_address, size, direction) dma_map_single_attrs(dev, cpu_address, size, direction, 0)
#define dma_unmap_single(dev, address, size, direction)   dma_unmap_page_attrs(dev, address, size, direction, 0)
#define dma_unmap_single_attrs(dev, address, size, direction, attributes) \
    dma_unmap_page_attrs(dev, address, size, direction, attributes)
#define dma_map_sg(dev, list, count, direction)   dma_map_sg_attrs(dev, list, count, direction, 0)
#define dma_unmap_sg(dev, list, count, direction) do { (void)(dev); (void)(list); (void)(count); } while (0)
#define dma_sync_single_for_device(dev, address, size, direction) \
    dma_sync_single_for_cpu(dev, address, size, direction)
#define dma_sync_single_range_for_cpu(dev, address, offset, size, direction) \
    dma_sync_single_for_cpu(dev, (address) + (offset), size, direction)
#define dma_sync_single_range_for_device(dev, address, offset, size, direction) \
    dma_sync_single_for_cpu(dev, (address) + (offset), size, direction)
#define dma_sync_sg_for_cpu(dev, list, count, direction)    barrier()
#define dma_sync_sg_for_device(dev, list, count, direction) barrier()
