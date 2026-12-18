/* kernel/driver_compatibility/linux/memory/io.c — ioremap over the OcarinaOs kernel MMIO window (see docs/kernel/memory.md, "Device memory"). */
#include <linux/io.h>
#include "driver_compatibility/linux/kernel_bridge.h"
#include <linux/ioport.h>
#include <linux/device.h>
#include <linux/string.h>

void __iomem *ioremap(resource_size_t physical_address, unsigned long size)
{
    return linux_compatibility_map_mmio(physical_address, size, 0);
}

void __iomem *ioremap_wc(resource_size_t physical_address, unsigned long size)
{
    return linux_compatibility_map_mmio(physical_address, size, 1);
}

void iounmap(volatile void __iomem *address)
{
    linux_compatibility_unmap_mmio(address);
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
