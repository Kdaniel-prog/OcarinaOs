/* kernel/linux_compatibility/io.c — ioremap over the OcarinaOs kernel MMIO window. */
#include <linux/io.h>
#include <linux/device.h>
#include "kernel_bridge.h"

void __iomem *ioremap(resource_size_t physical_address, unsigned long size)
{
    return linux_compatibility_map_mmio(physical_address, size);
}

/* The kernel MMIO window is a bump allocator without unmap, so mappings stay until reboot. */
void iounmap(volatile void __iomem *address)
{
    (void)address;
}

void __iomem *devm_ioremap(struct device *dev, resource_size_t physical_address, resource_size_t size)
{
    (void)dev;
    return ioremap(physical_address, size);
}
