/* kernel/driver_compatibility/linux/memory/io.c — ioremap over the OcarinaOs kernel MMIO window (see docs/kernel/memory.md, "Device memory"). */
#include <linux/io.h>
#include "driver_compatibility/linux/kernel_bridge.h"
#include <linux/ioport.h>
#include <linux/device.h>
#include <linux/string.h>
#include <linux/mm.h>
#include <linux/slab.h>

void __iomem *ioremap(resource_size_t physical_address, unsigned long size)
{
    return linux_compatibility_map_mmio(physical_address, size, 0);
}

void __iomem *ioremap_wc(resource_size_t physical_address, unsigned long size)
{
    return linux_compatibility_map_mmio(physical_address, size, 1);
}

/* TTM's write-back ioremap is safe only for RAM already mapped write-back by the kernel. */
void __iomem *ioremap_cache(resource_size_t address, unsigned long size)
{
    if (!size || address > U64_MAX - size || size > U64_MAX - offset_in_page(address) - (PAGE_SIZE - 1))
        return NULL;
    unsigned long count = PFN_UP(size + offset_in_page(address));
    if (count > UINT_MAX)
        return NULL;
    unsigned long *frames = kmalloc_array(count, sizeof(*frames), GFP_KERNEL);
    if (!frames)
        return NULL;
    for (unsigned long index = 0; index < count; index++)
        frames[index] = (address & PAGE_MASK) + index * PAGE_SIZE;
    void *base = linux_compatibility_map_frames(frames, count, 0);
    kfree(frames);
    return base ? (unsigned char __iomem *)base + offset_in_page(address) : NULL;
}

void memset_io(volatile void __iomem *address, int value, size_t count)
{
    memset((void __force *)address, value, count);
}

void iounmap(volatile void __iomem *address)
{
    linux_compatibility_unmap_mmio(address);
}

static void devm_iounmap_action(void *address)
{
    iounmap((void __iomem __force *)address);
}

/* lib/devres.c: the mapping goes away with the device's other managed resources. */
static void __iomem *devm_mapping_add(struct device *dev, void __iomem *address)
{
    if (address && devm_add_action_or_reset(dev, devm_iounmap_action, (void __force *)address))
        return NULL;
    return address;
}

void __iomem *devm_ioremap(struct device *dev, resource_size_t offset, resource_size_t size)
{
    return devm_mapping_add(dev, ioremap(offset, size));
}

void __iomem *devm_ioremap_wc(struct device *dev, resource_size_t offset, resource_size_t size)
{
    return devm_mapping_add(dev, ioremap_wc(offset, size));
}

/* Only write-combining mappings are available through this bridge. Do not silently cache a PCI aperture. */
void *memremap(resource_size_t address, size_t length, unsigned long flags)
{
    if (!(flags & MEMREMAP_WC) || !length || address > U64_MAX - (length - 1))
        return NULL;
    return linux_compatibility_map_mmio(address, length, 1);
}

void memunmap(void *address)
{
    if (address)
        linux_compatibility_unmap_mmio(address);
}

/* arch/x86/lib/iomem.c: x86 copies to and from MMIO with ordinary string moves. */
void memcpy_fromio(void *destination, const volatile void __iomem *source, size_t count)
{
    memcpy(destination, (const void __force *)source, count);
}

void memcpy_toio(volatile void __iomem *destination, const void *source, size_t count)
{
    memcpy((void __force *)destination, source, count);
}

struct resource iomem_resource = { .name = "PCI mem", .start = 0, .end = -1, .flags = IORESOURCE_MEM };
struct resource ioport_resource = { .name = "PCI IO", .start = 0, .end = IO_SPACE_LIMIT, .flags = IORESOURCE_IO };

/* No resource tree: each delegated PCI device owns its BARs, so a region is only recorded, not checked for overlap. */
struct resource *__devm_request_region(struct device *dev, struct resource *parent, resource_size_t start,
                                       resource_size_t size, const char *name)
{
    struct resource *region = devm_kzalloc(dev, sizeof(*region), GFP_KERNEL);
    if (region)
        *region = (struct resource){ .name = name, .start = start, .end = start + size - 1,
                                     .flags = (parent->flags & IORESOURCE_TYPE_BITS) | IORESOURCE_BUSY };
    return region;
}
