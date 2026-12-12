/* kernel/linux_compatibility/io.c — ioremap over the OcarinaOs kernel MMIO window. */
#include <linux/io.h>
#include "kernel_bridge.h"

void __iomem *ioremap(resource_size_t physical_address, unsigned long size)
{
    return linux_compatibility_map_mmio(physical_address, size);
}

/* Write-combining needs PAT setup in the kernel; uncached mappings are correct, only slower. */
void __iomem *ioremap_wc(resource_size_t physical_address, unsigned long size)
{
    return ioremap(physical_address, size);
}

/* The kernel MMIO window is a bump allocator without unmap, so mappings stay until reboot. */
void iounmap(volatile void __iomem *address)
{
    (void)address;
}

