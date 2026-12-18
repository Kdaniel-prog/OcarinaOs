/* kernel/driver_compatibility/linux/memory/io.c — ioremap over the OcarinaOs kernel MMIO window (see docs/kernel/memory.md, "Device memory"). */
#include <linux/io.h>
#include "driver_compatibility/linux/kernel_bridge.h"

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
