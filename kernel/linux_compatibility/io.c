/* kernel/linux_compatibility/io.c — ioremap over the OcarinaOs kernel MMIO window (see docs/memory.md, "Device memory"). */
#include <linux/io.h>
#include "kernel_bridge.h"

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
